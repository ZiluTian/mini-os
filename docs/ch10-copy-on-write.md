# Chapter 10 — Copy-on-write

`fork` is supposed to give a child a *copy* of the parent's address space.
The naive implementation is `memcpy` the whole thing: for a process with a
1 MB heap, `fork` copies 1 MB — and most of the time the child *immediately
`exec`s* and throws that copy away. Copying it was wasted work.

The fix is **copy-on-write (COW)**: `fork` *shares* the parent's frames
between the two page tables, and the *first write* to a shared frame is
what triggers the copy. A child that `exec`s without touching its inherited
heap has paid for *zero* copies. A child that writes to one page has paid
for *one page*. This is how real OSes make `fork` cheap, and it is the last
memory chapter — the fork chapter (11) is the process side of the same
idea.

## The two kinds of sharing

Before the code, the distinction that makes COW *and* shared text both
work, because they are *different* sharings:

- **COW sharing (private).** After `fork`, parent and child point at the
  *same* frame for a data page. The page is *private in intent* (each
  process should eventually have its own copy) but *shared in fact* (until
  someone writes). The PTE is marked `PTE_COW`. The *first write* copies the
  frame and unmarks the PTE. After that, the two processes have *different*
  frames.
- **Text sharing (read-only).** Every process that runs `cat` points at the
  *same* frames for `cat`'s text segment. The page is *shared in intent*
  (it is read-only; no one ever writes to it) so it is *never* copied. The
  PTE is *not* marked `PTE_COW` — it is marked read-only (no `PTE_WRITE`).
  A write to it is a *segfault*, not a copy.

The MMU (Chapter 8) already handles both: the `PTE_COW` branch copies on
write; the *absence* of `PTE_WRITE` kills on write. What this chapter builds
is the *setup* — the code that *creates* the COW pages at `fork` and the
*text pool* that *manages* the shared text frames.

## The COW setup (the memory half of `fork`)

`do_fork` (in `process.cpp`, Chapter 11) has a loop that, for every present
page, either bumps a text-pool refcount (text pages) or *shares* the frame
and marks both PTEs COW (data pages):

```cpp
    // share the physical pages (copy-on-write)
    for (int di = 0; di < PageTable::PD_ENTRIES; di++) {
        auto& tpt = c->pt.pd[di];
        if (!tpt) continue;
        for (int i = 0; i < PageTable::PT_ENTRIES; i++) {
            va_t va = (va_t)(di * PageTable::PT_ENTRIES + i) * PAGE;
            PTE& p = tpt->e[i];
            if (!p.present()) continue;
            if (va >= TEXT_LO && va < TEXT_MAX) {
                // shared executable segment: bump the text pool refcount
                textpool.get(&phys, c->prog_name, (va - TEXT_LO) / PAGE, nullptr);
            } else {
                phys.share((int)p.pfn);
                p.flags |= PTE_COW;
                // mark the parent's PTE COW too (first write by either copies)
                PTE& pp = parent->pt.pte(va);
                pp.flags |= PTE_COW;
            }
        }
    }
```

(The child's page table was just deep-copied from the parent's, above this
loop, so `p` is the *child's* PTE and `p.pfn` is the frame both now point
at.) For each data page:

1. `phys.share(p.pfn)` — increment the frame's refcount (it was 1, now 2).
2. `p.flags |= PTE_COW` — mark the *child's* PTE COW.
3. **`pp.flags |= PTE_COW` — mark the *parent's* PTE COW too.** This line is
   the subtle one, and it is the chapter's pitfall (below). *Both* PTEs
   must be COW, because the *first write by either process* should trigger
   the copy. If only the child's PTE were COW, the *parent* writing to the
   page would see a non-COW, writable PTE and write into the *shared*
   frame — corrupting the child's "copy" in place. Marking both means the
   MMU's COW check (Chapter 8) fires for *either* writer, and the copy
   happens exactly once, for the writer.

Note the *text* pages are treated differently: they are *not* COW-marked.
Instead, `textpool.get(..., nullptr)` (note the null `src` — "I'm not
providing source bytes, just claiming a share") bumps the *text pool's*
refcount for that (program, page). The child's text PTE still points at the
same frame, but the *ownership* of that frame is tracked in the text pool,
not in `phys.refcnt`. (Why the split? Below, with the `TextPool`.)

## The MMU's COW payoff (revisited)

When a COW-marked process *writes* to its page, `mmu_touch` (Chapter 8)
does the copy:

```cpp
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
```

- The frame is *still shared* (`refcnt > 1`): allocate a *new* frame,
  `memcpy` the old frame's 4 KB into it, repoint *this* PTE at the new
  frame, clear `PTE_COW`, and `unshare` the old frame (its refcount drops
  from 2 to 1 — the *other* process still has it). The two processes now
  have *different* frames; the writer's write goes to its private copy.
- The frame is *not actually shared* (`refcnt == 1`, even though the PTE is
  COW-marked): just clear the flag. (This can happen: a COW page whose
  sibling already copied, leaving us the sole owner — no copy needed.)
- **OOM during the copy:** if `phys.alloc` fails, the process is killed with
  137 (`SIGKILL`). A COW fault that can't allocate is a fatal OOM — the
  process can't write, so it dies. (The alternative, "retry later," would
  require a blocked-COW state; we don't build that. A 32 MB machine's COW
  OOM is a test, not a production concern.)

So the *whole* COW mechanism is: **mark at fork (both PTEs), copy at first
write (one frame), unmark.** The rest is bookkeeping (refcounts, the text
pool).

## The `TextPool`: shared, read-only, refcounted

The text pages are *never* copied, so their frames are *never* private —
they are shared for the *lifetime* of every process that runs that
program. The `TextPool` (in `memory.h`/`memory.cpp`) owns those frames and
refcounts them by *(program name, page index)*:

```cpp
class TextPool {
public:
    struct PageRef { int pfn; u32 refcnt; };
    // key: (program-name hash, page index)
    std::map<u64, PageRef> pages;

    int get(PhysMem* phys, const std::string& name, u32 page_idx, const u8* src); // map+share
    void put(PhysMem* phys, const std::string& name, u32 page_idx);               // unmap
};
```

`get` is "give me the frame for (name, page), mapping it from `src` if it's
not there yet":

```cpp
int TextPool::get(PhysMem* phys, const std::string& name, u32 page_idx, const u8* src) {
    u64 key = page_key(name, page_idx);
    auto it = pages.find(key);
    if (it != pages.end()) { it->second.refcnt++; return it->second.pfn; }
    int pfn = phys->alloc();
    if (pfn < 0) return -1;
    u8* dst = phys->ptr(pfn);
    if (src) memcpy(dst, src + (size_t)page_idx * PAGE, PAGE);
    else     memset(dst, 0, PAGE);
    pages[key] = {pfn, 1};
    return pfn;
}
```

- **Already mapped?** (Some other process is running this program's page.)
  Bump its refcount, return the *existing* frame. *No copy* — this is the
  "shared text" payoff: the second `cat` reuses the first `cat`'s text
  frames.
- **Not mapped?** Allocate a frame, `memcpy` the source page (or zero it,
  for a COW-`get` with no source), record it, return it.

`put` is the inverse — release one share, freeing the frame when the
refcount hits zero:

```cpp
void TextPool::put(PhysMem* phys, const std::string& name, u32 page_idx) {
    u64 key = page_key(name, page_idx);
    auto it = pages.find(key);
    if (it == pages.end()) return;
    if (--it->second.refcnt == 0) {
        phys->free(it->second.pfn);
        pages.erase(it);
    }
}
```

The key is `(hash(name) * 0x9E3779B97F4A7C15 + page_idx)` — a 64-bit
combination of the program name's FNV hash and the page index. Two
*different* programs never share a text frame (different name hash); two
processes running the *same* program share every text page (same key).

> **Design decision. Text frames are owned by the pool, not by
> `phys.refcnt`.** A COW frame's ownership is in `phys.refcnt` (the frame
> pool knows how many PTEs point at it). A *text* frame's ownership is in
> the `TextPool` (the pool knows how many *processes* map that
> (name, page)). Why not use `phys.refcnt` for text too? Because a text
> frame is shared by *an unbounded number of processes over time* — a
> `cat` runs, exits, another `cat` runs. The frame pool's `refcnt` is a
> *byte* (0–255) and is meant for "how many PTEs *right now*"; the text
> pool's `refcnt` is a `u32` and is meant for "how many *mappings over the
> program's whole life*." More importantly, the pool *remembers the source
> bytes* — a new `cat` can `get` its text frame from the pool even if the
> previous `cat` has exited, because the pool kept the frame alive (and
> could re-derive it from the `/bin` binary if needed). Separating the two
> ownership regimes keeps each one's *invariant* simple: "a COW frame is
> free when no PTE points at it" and "a text frame is free when no
> process maps it."

## Mapping and unmapping text: `map_text` / `unmap_text`

The `execve` path (Chapter 12) calls `map_text` to install a program's text
segment:

```cpp
int Kernel::map_text(Task* t, const std::string& name, const u8* data, u32 len) {
    u32 pages = (len + PAGE - 1) / PAGE;
    for (u32 i = 0; i < pages; i++) {
        int pfn = textpool.get(&phys, name, i, data);
        if (pfn < 0) return -E_NOMEM;
        PTE& p = t->pt.pte(TEXT_LO + i * PAGE);
        p.pfn = (u32)pfn;
        p.flags = PTE_PRESENT | PTE_USER;      // read-only
    }
    t->prog_name = name;
    t->text_pages = pages;
    return 0;
}
```

For each page of the program's "rodata" (the binary's read-only data,
Chapter 12), it `get`s the frame from the pool and maps it at
`TEXT_LO + i*PAGE` with flags `PTE_PRESENT | PTE_USER` — *no* `PTE_WRITE`.
That single missing bit is what makes the text *read-only*: a write to it
hits the MMU's `!(flags & PTE_WRITE)` branch and kills the process (139,
Chapter 8). The task records `prog_name` and `text_pages` so the *release*
path knows how many text pages to return to the pool.

`unmap_text` is the inverse (used at `exec` to drop the *old* program's
text before mapping the new one):

```cpp
void Kernel::unmap_text(Task* t) {
    if (!t->prog_name.empty() && t->text_pages) {
        for (u32 i = 0; i < t->text_pages; i++)
            textpool.put(&phys, t->prog_name, i);
        t->text_pages = 0;
    }
}
```

## Releasing a task's pages: the exit path

When a task terminates, `task_terminate` (Chapter 13) calls
`release_task_pages` to give back *every* frame it maps — and it must do so
*correctly for each kind of sharing*:

```cpp
void Kernel::release_task_pages(Task* t) {
    for (va_t page = 0; page < 0x04000000; page += (u32)PageTable::PT_ENTRIES * PAGE) {
        int di = (page >> 12) / PageTable::PT_ENTRIES;
        auto& tpt = t->pt.pd[di];
        if (!tpt) continue;
        for (int i = 0; i < PageTable::PT_ENTRIES; i++) {
            va_t va = page + (u32)i * PAGE;
            PTE& p = tpt->e[i];
            if (!p.present()) continue;
            if (va >= TEXT_LO && va < TEXT_MAX) {
                u32 pidx = (va - TEXT_LO) / PAGE;
                textpool.put(&phys, t->prog_name, pidx);
            } else if (p.flags & PTE_COW) {
                phys.unshare((int)p.pfn);
            } else {
                phys.free((int)p.pfn);
            }
        }
    }
    // free the PD tables themselves (host memory, not simulated frames)
}
```

Walk the three branches — this is where the two sharings *pay off
correctly*:

- **Text page** (`TEXT_LO..TEXT_MAX`): `textpool.put` — release *one share*
  of the shared text frame. If this was the last process running that
  program's page, the pool frees the frame; otherwise (another process is
  still running it) the frame survives. *The exiting process does not steal
  another process's text.*
- **COW page:** `phys.unshare` — decrement the frame's refcount; free only
  when it hits 0. If the *sibling* (parent or child) still maps the frame,
  it survives; if this was the last, it's freed. *The exiting process
  doesn't free a frame its sibling still uses.*
- **Private page** (no COW, not text): `phys.free` — this process was the
  sole owner; free it now.

If *any* of these were wrong, the bug would be a *use-after-free* or a
*leak* that only shows when one of a *pair* of processes exits — exactly
the kind of bug a test that `fork`s, `exec`s, and reaps in different
orders is built to catch (Chapter 21). The three-branch `release_task_pages`
is the memory side of "fork/exec/wait are safe"; the process side is the
next chapters.

## The whole COW story, in one trace

A parent P has a 1-page heap (frame 100, refcount 1). It `fork`s:

1. `do_fork` deep-copies P's page table into child C. Both P and C now have
   a PTE for the heap page pointing at frame 100.
2. The COW loop: `phys.share(100)` → refcount 2. `C.pte.flags |= COW`.
   `P.pte.flags |= COW`. (Both marked.)
3. C `exec`s a new program. `do_execve` calls `release_task_pages(C)`:
   the heap page is COW → `phys.unshare(100)` → refcount 1. *C's heap frame
   is not freed (P still has it); it's just no longer C's.* C maps the new
   program's text (from the pool). C's heap is now *empty* (fresh `heap_brk`).
   **C paid for zero heap copies** — it `exec`'d without touching the
   inherited heap.
4. P later writes to its heap page. `mmu_touch` sees COW, refcount 1 → just
   clears P's COW flag (no copy; C already dropped it).
5. Now P and C each `mmap` and write. P's page → frame 100 (its own). C's
   page → a *new* frame from the pool (COW on C's page? no — C's heap was
   released at `exec`, so C's new page is a fresh demand page, private).

The *expensive* case (a COW *copy*) happens when a child that did *not*
`exec` writes to an inherited page — e.g. a `fork` where the child runs a
*custom entry* (the `stress` program's workers, Chapter 22) and writes to a
shared heap page. Then step 3 doesn't happen, and the child's first write
triggers the `memcpy` in `mmu_touch`. *That* is the copy COW was designed
to *defer*: it happens only if and when the child actually needs its own
copy.

> **Pitfall we hit — the parent's PTE.** The first `do_fork` COW loop marked
> *only the child's* PTE `PTE_COW` (the `p.flags |= PTE_COW` line), not the
> parent's. The fork test that *read* from a shared page passed (reads
> don't check COW). The fork test that had the *parent* *write* to a shared
> page after `fork` then read from the *child* failed: the parent's write
> went straight into the *shared* frame (its PTE was writable, not COW),
> and the child read the parent's value — a "fork didn't copy" symptom that
> was actually "fork *over*-shared." The fix is the one extra line:
> `PTE& pp = parent->pt.pte(va); pp.flags |= PTE_COW;`. **COW is a property
> of the *frame's sharing*, not of one process's PTE — every PTE that
> points at a shared frame must carry the COW bit, or the MMU's per-writer
> copy won't fire for that writer.**

> **Run it.** COW is visible in `meminfo`'s "COW-shared" column. Boot, run
> `stress 4` (four busy-loop workers that `fork` with a custom entry and
> write to a shared page), and `meminfo` during the run — the "COW-shared"
> count is *nonzero* while the workers share frames, and drops as they
> write (each write copies a frame, unsharing it). After `stress` exits and
> is reaped, COW-shared is 0 again. You have *watched* copy-on-write: frames
> shared, then copied one-by-one on write, then freed.

> **Your move.**
> 1. A parent with 2 heap pages (frames 10, 11) forks. The child writes to
>    page 0 (frame 10) but not page 1 (frame 11). After the write, what are
>    the refcounts of frames 10 and 11, and which PTEs are COW? (Frame 10:
>    copied → child has a *new* frame, refcount of the *new* frame is 1,
>    frame 10's refcount drops to 1 (parent only), parent's PTE for frame 10
>    is no longer COW, child's PTE for its new frame is not COW. Frame 11:
>    still shared, refcount 2, *both* PTEs still COW.)
> 2. Why is a *write* to a text page a segfault (139) and not a COW copy?
>    What would it mean, semantically, for a process to "copy-on-write" its
>    *own program's code*? (It would mean the process can modify its own
>    executable — self-modifying code. That is a *different* (and usually
>    wrong) capability; the OS *forbids* it by making text read-only. COW is
>    for *data*; text is *invariant*.)
> 3. The `TextPool` keys on `(name hash, page index)`. Two *different*
>    programs happen to have the *same* FNV-64 hash of their names (a
>    collision). What goes wrong, and how would you detect it? (They'd share
>    text frames — `program A`'s code mapped into `program B`'s text
>    region. Detection: a test that runs two same-named-hash programs and
>    checks each sees its *own* rodata. The real fix is to key on the
>    *content* hash, not the name — but the name hash is a deliberate
>    simplification for a 21-program OS; the collision probability over 21
>    names is negligible.)

Next: [Chapter 11 — fork](ch11-fork.html).
