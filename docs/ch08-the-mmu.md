# Chapter 8 — The MMU

A process must be able to *use memory it has asked for* and *nothing it
hasn't*. That is the job of the **MMU** — the memory-management unit. On
x86 it is silicon: the CPU walks the page tables you pointed at with `CR3`,
translates every load and store, and raises `#PF` if a page is absent or
the access is not allowed. We are not building silicon, but we *are*
building the same *logic*: a walk of a two-level page table, a set of
permission bits, and a fault handler that decides "give it the page," "copy
the page (COW)," or "kill it."

The MMU in this OS is one function — `Kernel::mmu_touch` — plus a fault
handler, `page_fault`. Everything that moves bytes between user memory and
kernel memory goes through them.

## The page table: two levels, 10+10+12

The types are in `memory.h`:

```cpp
struct PTE {
    u32 pfn;
    u32 flags;
    bool present() const { return flags & PTE_PRESENT; }
};

class PageTable {
public:
    static constexpr int PD_ENTRIES = 1024;   // 4 MB regions
    static constexpr int PT_ENTRIES = 1024;   // pages per region

    struct PtTable {
        PTE e[PT_ENTRIES];
        PtTable() { for (int i = 0; i < PT_ENTRIES; i++) e[i].pfn = 0, e[i].flags = 0; }
    };

    PageTable() = default;
    // deep-copy the table structure + PTEs (frames are shared by the caller)
    void clone_from(const PageTable& o);

    PTE& pte(va_t va) {
        int di = (va >> 12) / PT_ENTRIES;      // top 10 bits
        int ti = (va >> 12) % PT_ENTRIES;     // next 10 bits
        if (!pd[di]) pd[di] = std::make_unique<PtTable>();
        return pd[di]->e[ti];
    }
    bool present(va_t va) const {
        int di = (va >> 12) / PT_ENTRIES;
        if (di >= PD_ENTRIES || !pd[di]) return false;
        int ti = (va >> 12) % PT_ENTRIES;
        return pd[di]->e[ti].present();
    }
    // ...
    // public: fork (process.cpp) and task teardown (kernel.cpp) walk it
    std::array<std::unique_ptr<PtTable>, PD_ENTRIES> pd;
};
```

A 32-bit VA is split three ways (Chapter 2's map):

```
 31           22 21           12 11            0
+---------------+---------------+---------------+
|  PD index     |  PT index     |  byte offset  |
|   (10 bits)   |   (10 bits)   |   (12 bits)   |
+---------------+---------------+---------------+
      di                ti              offset
```

- The **top 10 bits** (`di`) index a *page directory* entry: a 4 MB region
  of the 4 GB space. `PD_ENTRIES = 1024` regions.
- The **next 10 bits** (`ti`) index a *page-table entry* within that
  region: a 4 KB page. `PT_ENTRIES = 1024` pages per region.
- The **low 12 bits** are the byte offset inside the frame (never stored in
  the PTE — that is what "12" is for).

`pd` is an array of 1024 optional `PtTable`s. A `PtTable` is 1024 PTEs.
Only the regions a process actually touches have a `PtTable` allocated —
`pte(va)` *lazily* allocates the `PtTable` for region `di` the first time a
VA in that region is touched. So a fresh process's page table costs one
1024-entry array *per region it uses*, not 1024 of them. (On real x86 the
directory is always present; the per-region laziness here is an optimization
that keeps the PCB small.)

`clone_from` is the deep-copy the fork path uses (Chapter 10): it copies the
*table structure and the PTEs* — `pd[i] = make_unique<PtTable>(*o.pd[i])` —
but *not* the frames the PTEs point at. The frames are shared by the caller
(COW, below). That single distinction — "copy the map, share the
territory" — is the whole of a cheap `fork`.

## `mmu_touch`: the walk

Every copy-in/out (and the syscall layer) calls `mmu_touch` to get a *host
pointer* for a VA range. It is the MMU:

```cpp
u8* Kernel::mmu_touch(Task* t, va_t va, u32 len, bool write) {
    if (len == 0) return nullptr;
    if (va > UINT32_MAX - len) return nullptr;
    va_t first = va & ~(va_t)(PAGE - 1);
    va_t last  = (va + len - 1) & ~(va_t)(PAGE - 1);
    for (va_t page = first; page <= last; page += PAGE) {
        PTE& pte = t->pt.pte(page);
        if (!pte.present()) {
            page_fault(t, page, write);
            if (t->state != TASK_RUNNING) return nullptr;  // SIGSEGV delivered
            PTE& q = t->pt.pte(page);
            if (!q.present()) return nullptr;
        } else if (write) {
            if (!(t->pt.pte(page).flags & PTE_WRITE)) {
                task_terminate(t, 139);     // SIGSEGV (text write etc.)
                return nullptr;
            }
            if (t->pt.pte(page).flags & PTE_COW) {
                int pfn = (int)pte.pfn;
                if (phys.refcnt[pfn] > 1) {
                    int npfn = phys.alloc();
                    if (npfn < 0) { task_terminate(t, 137); return nullptr; } // OOM -> SIGKILL
                    memcpy(phys.ptr(npfn), phys.ptr(pfn), PAGE);
                    pte.pfn = (u32)npfn;
                    pte.flags &= ~PTE_COW;
                    phys.unshare(pfn);
                } else {
                    pte.flags &= ~PTE_COW;   // exclusive now
                }
            }
        }
    }
    // every page in [first, last] is present now; hand back the frame that
    // the first VA actually maps to (callers never span more than one page)
    return phys.ptr((int)t->pt.pte(first).pfn);
}
```

Walk it for a *read* of a VA that is not yet mapped:

1. **Bounds.** `va > UINT32_MAX - len` ⇒ the range overflows a 32-bit VA.
   Return null (the caller treats that as a fault). This is the
   *arithmetic* guard; the permission checks are below.
2. **Page range.** `first` = the page containing `va`; `last` = the page
   containing `va+len-1`. A copy may span several pages (they are not
   contiguous in the frame pool), so the MMU handles each page.
3. **Present?** If the PTE is not present, call `page_fault`. (Below.)
   If the fault handler killed the task, `t->state != TASK_RUNNING` and we
   return null. Otherwise re-check: the PTE should now be present.
4. **Write checks** (only if `write`):
   - **Not writable** (`!(flags & PTE_WRITE)`): this is a write to a
     read-only page — e.g. a write into the program's *text* segment (which
     is mapped `PTE_USER` but *not* `PTE_WRITE`, Chapter 10). That is a
     segfault: `task_terminate(t, 139)` — 139 is `128 + SIGSEGV` (11), the
     Unix "killed by signal" exit code. The process dies.
   - **COW** (`flags & PTE_COW`): the page is *shared*. If the frame's
     refcount is `> 1` (someone else has it), **copy**: allocate a new
     frame, `memcpy` the old frame's bytes into it, point the PTE at the new
     frame, clear `PTE_COW`, and `unshare` the old frame. If the refcount is
     already 1 (we thought it was shared, but we are the only owner now),
     just clear `PTE_COW` — no copy needed. *This is copy-on-write, in the
     few lines it is.* (Chapter 10 explains the fork path that *creates*
     these COW pages.)
5. **Result.** After the loop, every page in the range is present and
   writable (if requested). Return the host pointer to the frame of the
   *first* page. (The comment says "callers never span more than one
   page" — the `cp_*` functions below call `mmu_touch` *per page*, so this
   single-frame return is correct. If a caller *did* span pages, it would
   get only the first frame — the per-page `cp_*` loop is what makes
   spanning safe.)

`page_fault` is the "what do I do about an absent page" decision:

```cpp
void Kernel::page_fault(Task* t, va_t va, bool write) {
    // where are demand pages allowed?
    bool in_heap  = (va >= HEAP_LO  && va < HEAP_MAX);
    bool in_data  = (va >= 0x03000000u && va < 0x03C00000u);
    if (!in_heap && !in_data) {
        kprint("segfault: pid %d (%s) at va 0x%08x (write=%d)\n",
               (int)t->pid, t->comm, va, write ? 1 : 0);
        task_terminate(t, 139);
        return;
    }
    int pfn = phys.alloc();
    if (pfn < 0) {
        kprint("out of memory: pid %d (%s)\n", (int)t->pid, t->comm);
        task_terminate(t, 137);
        return;
    }
    memset(phys.ptr(pfn), 0, PAGE);
    PTE& pte = t->pt.pte(va);
    pte.pfn = (u32)pfn;
    // user data pages are always writable (text pages never fault: they are
    // pre-mapped read-only and shared through the TextPool)
    pte.flags = PTE_PRESENT | PTE_USER | PTE_WRITE;
}
```

Three outcomes:

- **The VA is not in a demand-able region.** Demand paging is *only*
  allowed in the heap (`HEAP_LO..HEAP_MAX`) and the data window
  (`0x03000000..0x03C00000`). A fault *anywhere else* — e.g. `0x00000000`
  (NULL), or `0x05000000` (above the stack) — is a genuine segfault:
  print it, kill with 139. This is the "you accessed memory you don't
  have" case, and the *region check* is what makes it a segfault instead of
  a silent allocation.
- **The frame pool is empty.** OOM. Kill with 137 (`128 + SIGKILL`, 9).
  (The *write* side of a COW copy that can't allocate also kills with 137,
  above.)
- **A demand page in a legal region.** Allocate a frame, zero it, map it
  `PRESENT|USER|WRITE`. *Zeroing is deliberate*: a real OS's demand page is
  zeroed (a fresh page must not leak the previous owner's data). Here the
  "previous owner" is whatever the frame pool last held, so we `memset` it.
  That is why a fresh `mmap` reads zeros.

> **Design decision. Demand paging is *region-gated*, not "anywhere."** A
> real OS can demand-page any *private* mapping; here, only the heap and
> data windows. The reason is the *address map* (Chapter 2): the text region
> is *pre-mapped* read-only (it never faults — it is mapped at `execve`,
> Chapter 12), the stack region is *not actually used* for C-stack pushes
> (coroutines carry their frames on the host heap, Chapter 1), so the only
> regions that *grow* are the heap (via `mmap`) and the scratch/data window
> (via the `u::` helpers). Gating demand paging to exactly those regions is
> what turns "a bad pointer" into a *crash with a message* instead of "the
> OS quietly allocated a page at a nonsense address." The region check is
> the MMU's *policy*; the walk is its *mechanism.*

## The copy-in / copy-out: the only door between worlds

Now the two functions that make the whole user/kernel memory wall real.
They are in `src/uio.h` — "user I/O" — and they are *the* MMU's consumer:

```cpp
inline bool cp_to_user(Kernel* k, Task* t, va_t va, const u8* src, u32 n) {
    u32 done = 0;
    while (done < n) {
        va_t page = va & ~(va_t)(PAGE - 1);
        u32 room = (u32)page + PAGE - va;
        u32 c = (n - done < room) ? n - done : room;
        u8* host = k->mmu_touch(t, va, c, true);
        if (!host) return false;
        memcpy(host + (va - page), src + done, c);
        done += c;
        va += c;
    }
    return true;
}

inline bool cp_from_user(Kernel* k, Task* t, va_t va, u8* dst, u32 n) {
    u32 done = 0;
    while (done < n) {
        va_t page = va & ~(va_t)(PAGE - 1);
        u32 room = (u32)page + PAGE - va;
        u32 c = (n - done < room) ? n - done : room;
        u8* host = k->mmu_touch(t, va, c, false);
        if (!host) return false;
        memcpy(dst + done, host + (va - page), c);
        done += c;
        va += c;
    }
    return true;
}
```

They are identical in shape (write vs. read), so read one:

- **Loop per page.** A buffer may span several pages, and those pages are
  *not* contiguous in the frame pool (page 100 might be in frame 5, page
  101 in frame 900). So the copy is done *page by page*: compute how many
  bytes fit in the current page (`room`), `mmu_touch` *that* slice (which
  walks the table, faults in any missing page, enforces permissions), get a
  host pointer into *that* frame, `memcpy` the slice, and advance.
- **`mmu_touch` per page** is what makes spanning safe: each call returns a
  host pointer for *one* page, and the `memcpy` stays within that page
  (because `c ≤ room`).
- **Return `false` on any fault.** The caller (a syscall) turns that into
  `-E_ACCES` (Chapter 5). A user buffer that points at an unmapped or
  read-only page is *rejected*, not crashed on.

There is a third, tiny helper — `user_cstr` — for the *string* arguments of
path-taking syscalls (`open`, `chdir`, …): it `cp_from_user`s the bytes
into a kernel `std::string` and NUL-truncates. If the VA is bad, it returns
an empty string, and the syscall returns `-E_NOENT`.

> **Design decision. All user data crosses the boundary through `cp_*`.**
> No kernel function ever dereferences a user `va_t` directly. The *only*
> path from a user virtual address to a byte is `cp_from_user`/`cp_to_user`
> → `mmu_touch` → frame pool. That single invariant is what makes the
> "user memory is private" claim *true* rather than *aspirational*: a
> program's bad pointer cannot corrupt the kernel, because the kernel never
> *follows* the pointer — it *translates* it, page by page, and refuses if
> the translation fails. (The `scratch` buffer, Chapter 6, is the user side
> of this door: a VA the program *owns*, into which it stages data before
> handing the VA to the kernel.)

## `mmap` / `munmap`: the user's memory syscalls

Now the syscalls that *grow* and *shrink* the user address space. They are
the simplest in the OS, and they reveal how little the kernel has to do,
because of demand paging:

```cpp
SResult Kernel::sc_mmap(Task* t, s64 a0, s64, s64, s64) {
    u32 len = (u32)a0;
    if (len == 0) return SResult{-(s64)E_BADF, nullptr};
    u32 pages = (len + PAGE - 1) / PAGE;
    u32 start = t->heap_brk;
    u32 end = start + pages * PAGE;
    if (start < HEAP_LO || end > HEAP_MAX) return SResult{-(s64)E_NOMEM, nullptr};
    t->heap_brk = end;
    return SResult{(s64)start, nullptr};      // pages materialize on first touch
}
```

`mmap` does *almost nothing*: it advances the `heap_brk` cursor (the
"next free heap VA") and returns the range. **It allocates no frames.**
The comment says it all — "pages materialize on first touch." The frames
come from `page_fault`, later, when the program actually reads or writes
the memory. That is demand paging, and it is why `mmap` is cheap: a program
can `mmap` 16 MB and touch 1 page, and only 1 frame is used.

The `HEAP_LO`/`HEAP_MAX` check is the *wall* (Chapter 2): a process cannot
`mmap` past its 16 MB heap. The `start < HEAP_LO` half is defensive
(`heap_brk` should never go below `HEAP_LO`, but the check is there).

`munmap` is the inverse — it *releases* frames:

```cpp
SResult Kernel::sc_munmap(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0;
    u32 len = (u32)a1;
    if (len == 0 || va > UINT32_MAX - len) return SResult{-(s64)E_BADF, nullptr};
    va_t first = va & ~(va_t)(PAGE - 1);
    va_t last  = (va + len - 1) & ~(va_t)(PAGE - 1);
    for (va_t page = first; page <= last; page += PAGE) {
        PTE& p = t->pt.pte(page);
        if (!p.present()) continue;
        if (page >= TEXT_LO && page < TEXT_MAX)
            textpool.put(&phys, t->prog_name, (page - TEXT_LO) / PAGE);
        else if (p.flags & PTE_COW)
            phys.unshare((int)p.pfn);
        else
            phys.free((int)p.pfn);
        p.flags = 0;
    }
    return SResult{0, nullptr};
}
```

For each page in the range: if it's a *text* page, release it to the
shared-text pool (Chapter 10); if it's a *COW* page, `unshare` (free only
when the refcount hits 0); otherwise (a private heap page) `free` it
outright. Then clear the PTE. Note it does *not* move `heap_brk` back —
`munmap` in this OS is "release these frames," not "shrink the heap."
(The `u::scratch` helper, Chapter 6, `munmap`s a buffer it no longer needs
and re-`mmap`s a bigger one; the cursor only ever moves forward.)

> **Run it.** Watch demand paging happen. Boot, then:
>
> ```
> mini-os:/$ meminfo
> mem: 32 MB total | 118 pages used | 8074 free | 0 COW-shared | 5 shared-text
> kernel heap allocations: 143
> mini-os:/$ mallbench
> ```
>
> (`mallbench` is a program that `mmap`s a big buffer, touches a few pages,
> and reports. You will see the used-page count jump by *the pages it
> touched*, not the pages it `mmap`'d — that is demand paging, visible.)
> After `mallbench` exits and is reaped, `meminfo` drops back. The OS
> *gave* the program 16 MB of address space, and *charged* it only for
> what it used.

## The memory model, from the program's point of view

Pull the pieces together. A program's view of memory is:

- **Text** (`0x00400000..`): read-only, shared. Mapped at `execve` from the
  program's "binary" (Chapter 12). It *never* faults (it is pre-mapped); a
  write to it is a segfault (139).
- **Heap** (`0x01000000..`, grows up via `mmap`): demand-paged, private,
  writable. The `heap_brk` cursor marks the top.
- **Scratch/data** (`0x03000000..0x03C00000`): demand-paged, private,
  writable. The `u::` helpers' home.
- **Stack** (`0x04000000` down): *reserved, not used* by C-stack pushes
  (coroutine frames live on the host heap). The window exists for the
  *address-space discipline*; a program that touches it would fault (it's
  outside the demand-able regions).

And the *kernel's* view is: one global frame pool (`phys`), one page table
per task (`t->pt`), and `mmu_touch` as the *only* translation. That
duality — "the program sees a 4 GB space; the kernel sees 8192 frames and a
walk" — is the entire MMU.

> **Pitfall we hit — the overflow guard is load-bearing.** The first
> `mmu_touch` did not have the `if (va > UINT32_MAX - len) return nullptr;`
> line. A test passed a `va` near `0xFFFFFF00` with `len = 0x200`:
> `va + len` *wrapped* past `UINT32_MAX` back to a small number, `last`
> became a small page, the loop "succeeded" over the wrong range, and the
> `cp_*` copied into a *different* frame than the caller expected — a
> silent data-corruption bug that no single-page test could catch (every
> single-page call is fine; only the *spanning* call is wrong). The fix is
> the one-line guard at the top of `mmu_touch`: refuse any range that
> overflows the 32-bit VA space. **When you add an offset to an address,
> check the sum against the type's max *before* you use it** — the wrap is
> the bug, and the wrap is invisible until the range is wide enough to
> cross the top of the address space.

> **Your move.**
> 1. For `va = 0x01000ABC`, `len = 0x300`: compute `first`, `last`, and how
>    many `mmu_touch` calls `cp_to_user` makes. (Answer: `first =
>    0x01000000`, `last = 0x01000000` + … `0x01000ABC + 0x300 - 1 =
>    0x01000DBB`, so `last = 0x01000000`; *one* page, *one* call. Now try
>    `va = 0x01000F00`, `len = 0x300` — that spans *two* pages and makes
>    *two* calls.)
> 2. Why does `page_fault` zero the new frame? What would a user program
>    observe if it did *not* zero it? (It would read *whatever the frame
>    pool last held* — possibly another process's data. That is both a
>    privacy hole and a correctness hole: a "fresh" page with stale data is
>    a bug waiting to happen.)
> 3. A program `mmap`s 4 MB but only writes to the first page. How many
>    frames does it actually use? How many does `meminfo` report as used?
>    (One frame, one page. `mmap` reserved the *address space*; the frame
>    came from `page_fault` on the first write.)

Next: [Chapter 9 — The kernel heap](ch09-the-kernel-heap.html).
