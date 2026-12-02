# Chapter 7 — Physical memory

An OS owns memory. On real hardware "owning memory" means: the machine has N
bytes of RAM, the kernel keeps a record of which pages are free, and *every*
other user of memory goes through the kernel's allocator. In this OS, the
machine is a `std::vector<u8>`, and the kernel's record of which pages are
free is a **bitmap**. This chapter builds the frame pool — the thing every
later memory chapter stands on.

## The frame pool

`PhysMem` (in `src/memory.h` / `memory.cpp`) is the entire physical
machine:

```cpp
class PhysMem {
public:
    PhysMem() : ram(PHYS_BYTES), used((NPAGES + 63) / 64, 0), refcnt(NPAGES, 0) {}

    int alloc();                 // pfn or -1 (OOM)
    void free(int pfn);          // unconditionally mark free (refcnt must be 0)
    void share(int pfn)  { refcnt[pfn]++; }
    void unshare(int pfn);      // decrement; caller frees when it reaches 0
    u8*  ptr(int pfn) { return ram.data() + (size_t)pfn * PAGE; }
    int  free_frames() const;
    u32  used_bytes() const { return (u32)(NPAGES - free_frames()) * PAGE; }

    // exposed for the MMU's COW path (kernel.cpp) and tests
    std::vector<u8>   ram;
    std::vector<u64>  used;
    std::vector<u8>   refcnt;
};
```

Three members, three ideas:

- **`ram`** — the 32 MB of "physical memory," a flat host `std::vector<u8>`.
  Frame `pfn` lives at `ram.data() + pfn * PAGE`. `ptr(pfn)` is the only way
  to get a *host pointer* into a frame, and it is used by the MMU (Chapter 8)
  when it has finished translating a VA and is about to copy bytes.
- **`used`** — the **free-frame bitmap**: `used[pfn >> 6] & (1 << (pfn & 63))`
  means frame `pfn` is allocated. 8192 frames ⇒ 128 bits ⇒ two 64-bit words.
  (The `NPAGES % 64` remainder is handled in `free_frames`, below.)
- **`refcnt`** — one byte per frame: how many page-table entries *currently
  share* this frame. `1` = one owner; `>1` = shared (copy-on-write, Chapter
  10). A frame may only be freed when its refcount is 0.

Allocation is **first-fit over the bitmap**:

```cpp
int PhysMem::alloc() {
    for (size_t i = 0; i < NPAGES; i++) {
        size_t w = i >> 6, b = (size_t)(i & 63);
        if (!(used[w] & (1ull << b))) {
            used[w] |= (1ull << b);
            refcnt[i] = 1;
            return (int)i;
        }
    }
    return -1;
}
```

The lowest free frame wins. `O(NPAGES)` — 8192 iterations, a few thousand
host cycles. We could do a smarter allocator (buddy, best-fit, a free list);
we don't, because at 32 MB *any* frame allocator is fast, and first-fit is
the one you can *trace by hand* when a test says "frame 41 is free, so why
did `alloc` give me 57?" (Answer: it didn't — 41's bitmap bit was already
set; go look.)

Freeing is the inverse, with the refcount guard:

```cpp
void PhysMem::free(int pfn) {
    if (pfn < 0 || pfn >= NPAGES) return;
    refcnt[pfn] = 0;
    used[pfn >> 6] &= ~(1ull << (pfn & 63));
}

void PhysMem::unshare(int pfn) {
    if (refcnt[pfn] > 0) refcnt[pfn]--;
    if (refcnt[pfn] == 0) free(pfn);
}
```

`free` is *unconditional* (it forces `refcnt = 0`) and is only called when
the frame has no other owner; `share`/`unshare` are the refcounted path used
by COW. The split keeps the "who owns this frame" question answerable in
one place.

`free_frames` is the one function with a subtle off-by-N, and it is worth
the attention because bitmap padding is where real allocators bleed:

```cpp
int PhysMem::free_frames() const {
    int n = 0;
    for (auto w : used) n += pop64(~w);
    // clear the bits past NPAGES in the last word
    int pad = 64 - (NPAGES % 64);
    if (pad != 64) n -= pop64(~used.back() & ((1ull << pad) - 1));
    return n;
}
```

`~w` flips each word and counts set bits — the *free* frames in that word.
But the last word has `64 - (8192 % 64) = 64 - 0 = 64`… wait, `8192 % 64
== 0`, so `pad == 64` and the correction is a no-op *for this machine*. The
correction exists because `NPAGES` is a *design decision* (Chapter 2), and
if you change it to, say, 8000, the last word has 48 real frames and 16
padding bits that are never set by `alloc` but *are* set in `~w` — and
`free_frames` would overcount by 16. The `pop64(~used.back() & ((1ull <<
pad) - 1))` term subtracts exactly those phantom free frames. (On this
machine `NPAGES` is a multiple of 64, so you won't see it fire — but the
`meminfo` test would fail *loudly* the day you changed `NPAGES` and forgot
this. That is the point of writing it: the invariant is explicit, not
assumed.)

> **Design decision. A bitmap, not a free list.** A free list ("a linked
> list of free frames") is faster to allocate (pop the head) but slower to
> reason about: the list *is* the state, and a corrupted list is invisible.
> A bitmap is the *complement*: the state is "which bits are set," and
> `free_frames` can recompute it from scratch at any time. For a 32 MB
> machine the bitmap is 128 bytes and `alloc` is a linear scan; for a 32 GB
> machine it would be 4 KB and `alloc` would be slow — at which point a
> buddy allocator earns its keep. We are at the small end, so we take the
> *auditable* allocator, not the *fast* one. The decision is the same one a
> real embedded OS makes: **match the allocator to the machine, not to the
> benchmark.**

## `meminfo`: the OS reports on itself

The frame pool is visible to user programs through `meminfo`, a syscall
(`SYS_MEMINFO`) that fills a `MemInfo` struct and copies it to user memory:

```cpp
// syscall.cpp
SResult Kernel::sc_meminfo(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0; u32 n = (u32)a1;
    MemInfo mi{};
    mi.total_frames = NPAGES;
    mi.free_frames = phys.free_frames();
    mi.used_bytes  = phys.used_bytes();
    // ... per-task breakdown ...
    if (n < sizeof(MemInfo)) return SResult{-(s64)E_BADF, nullptr};
    if (!cp_to_user(this, t, va, (u8*)&mi, sizeof mi)) return SResult{-(s64)E_ACCES, nullptr};
    return SResult{0, nullptr};
}
```

The `meminfo` program (Chapter 22) prints it:

```
mini-os:/$ meminfo
mem: 32 MB total | 118 pages used | 8074 free | 0 COW-shared | 5 shared-text
kernel heap allocations: 143
```

(Exact numbers depend on what is running; the point is the *shape*: total,
used, free, plus how many frames are COW-shared and how many live in the
shared-text pool. The used count is frames *mapped by some page table* —
usually a small fraction of the 32 MB: the shell's text and heap, plus
whatever else is alive.) `meminfo` is the OS's own answer to "how much memory
is there, and who is using it?" — and because it is a syscall, it is
*trustworthy* (the kernel reports its own pool, not a user's guess). The
`mallbench` program (Chapter 22) hammers `mmap` until the pool is exhausted
and verifies `meminfo` still agrees — a test that the allocator and the
reporting can't drift apart.

> **Run it.** Boot and type `meminfo`. You should see a small used count
> (the shell's text, its heap, the kernel's own structures). Now run
> `stress 8` (eight busy loops) and `meminfo` again — the used count grows
> (each task has its own page table and heap), and after the `stress` tasks
> finish and are reaped, `meminfo` shrinks back. *Watch memory go up and
> down with the process table.* That is the whole "an OS manages memory"
> idea, in one command.

## What "a page" is, concretely

Before the next chapter, fix the vocabulary, because Chapter 8 is all of it:

- A **frame** (pfn) is a 4096-byte chunk of `ram`. Frames are *physical*.
- A **page** is a 4096-byte chunk of a *virtual* address. Pages are what a
  process sees.
- A **page-table entry (PTE)** maps a page → a frame, with flags
  (Chapter 2: `PTE_PRESENT`, `PTE_WRITE`, `PTE_USER`, `PTE_COW`).
- A **page table** is a task's map of "which of my virtual pages are mapped,
  to which frame, with what permissions."

The frame pool is *global* (one machine); the page table is *per-task*
(embedded in the PCB, Chapter 3). The MMU (next chapter) is the bridge: it
takes a task and a virtual address, consults the task's page table, and
hands back a *host pointer into the frame pool* — or faults.

> **Your move.**
> 1. Write a one-paragraph (no code) explanation of why `alloc` sets
>    `refcnt[i] = 1` rather than leaving it 0. What breaks in `unshare` if
>    a freshly allocated frame had `refcnt = 0`?
> 2. `NPAGES` is 8192. Suppose you changed it to 8000. Walk through
>    `free_frames` on the *last* word and show the overcount. (This is the
>    `pad` term. Do the bit arithmetic.)
> 3. Add a `kprint` in `alloc` that fires only when the scan reaches the
>    end and returns `-1`. Boot with a `mallbench` that mmaps until OOM and
>    read the message. (The OOM path in `page_fault`, Chapter 8, is where
>    the *task* side of this shows up: a `SIGKILL`, exit 137.)

Next: [Chapter 8 — The MMU](ch08-the-mmu.html).
