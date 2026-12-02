# Chapter 9 — The kernel heap

The kernel itself allocates memory — constantly. A `sc_read` stages a
kernel buffer (`kheap.alloc(n)`); a `File` is a `kheap.alloc(sizeof(File))`;
a TCP segment's receive buffer is `kheap.alloc(...)`; the network stack's
frame queues, the ARP table, the socket structs — all of it comes from one
place: the **kernel heap**, `KHeap`. This chapter builds it, and in doing
so it makes a point that is easy to miss: **the kernel's memory is not
user memory**, and it must not be.

## Why the kernel has its own heap

A user program gets memory from `mmap` (Chapter 8): the kernel advances
`heap_brk`, and frames materialize on demand. The kernel *cannot* do that
for itself, because:

- The kernel is not a task. It has no `heap_brk`, no page table, no address
  space. "The kernel's heap" is not a *virtual* region the MMU manages —
  it is a pool of *host* memory the kernel uses directly, by *host
  pointer*.
- Kernel code needs a *host pointer it can `memcpy` through right now.* A
  user `mmap` gives a VA that only the MMU can translate; the kernel wants
  a `u8*` it can use *immediately* (to stage a syscall's buffer, to hold a
  `File`, to queue a network frame). Translating its own allocations
  through the MMU would be circular (the MMU needs kernel memory to run).

So the kernel has a *separate* allocator: a 2 MB host region, with a
first-fit-with-coalescing scheme. It is the "buddy allocator" of a real
kernel heap, at the scale this OS needs.

```cpp
class KHeap {
public:
    static constexpr size_t KHEAP_BYTES = 2 * 1024 * 1024;
    KHeap() : base(new u8[KHEAP_BYTES]) {
        memset(base, 0, KHEAP_BYTES);
        write_hdr(base, KHEAP_BYTES - HDR, true);
    }
    ~KHeap() { delete[] base; }

    u8* alloc(u32 n);           // nullptr on OOM
    void release(u8* p);
    u32 total_allocs() const { return allocs_; }

private:
    static constexpr size_t HDR = 8;          // u32 size, u32 free-flag
    u8* base;
    u32 allocs_ = 0;

    void write_hdr(u8* p, u32 size, bool free) {
        u32* h = (u32*)p;
        h[0] = size; h[1] = free ? 1 : 0;
    }
    bool is_free(u8* p) const { return ((u32*)p)[1] != 0; }
    u32 block_size(u8* p) const { return ((u32*)p)[0]; }
};
```

The layout is a *chain of blocks*, each preceded by an 8-byte header
(`u32 size, u32 free-flag`). At construction, the whole 2 MB is one free
block (`write_hdr(base, KHEAP_BYTES - HDR, true)`). Allocation *splits* a
free block; release *coalesces* adjacent free blocks. The returned pointer
is `p + HDR` — *after* the header, so the header sits just before the user
bytes (the classic "the header is at `ptr - HDR`" arrangement `release`
relies on).

## Allocation: first-fit, with a split

```cpp
u8* KHeap::alloc(u32 n) {
    n = (n + 7) & ~7u;
    if (n >= KHEAP_BYTES - HDR) return nullptr;
    u8* p = base;                             // walk block headers from start
    while (p < base + KHEAP_BYTES - HDR) {
        u32 sz = block_size(p);
        if (sz == 0 || sz >= KHEAP_BYTES) break;  // corrupt guard
        if (is_free(p) && sz >= n) {
            if (sz >= n + HDR + 8) {           // split
                u8* q = p + HDR + n;
                write_hdr(q, sz - n - HDR, true);
                write_hdr(p, n, false);
            } else {
                write_hdr(p, sz, false);
            }
            allocs_++;
            return p + HDR;
        }
        p += sz + HDR;
    }
    return nullptr;
}
```

Walk it:

- **Align.** `n = (n + 7) & ~7u` rounds the request up to a multiple of 8.
  (The header is 8 bytes; aligning keeps every block header 8-byte aligned,
  which keeps the `u32*` writes in `write_hdr` well-aligned on x86.)
- **Too big?** If `n` is almost the whole heap, there is no room for a
  header + user bytes; return null (OOM).
- **First-fit scan.** Walk the block chain from `base`. For each block:
  read its size; **corrupt guard** — `sz == 0` or `sz >= KHEAP_BYTES` means
  the header is garbage (or we've walked off the end), so stop. (A *corrupt*
  heap should fail *loudly*, not loop forever or return a wild pointer.)
  If the block is free and big enough, allocate it.
- **Split.** If the block is *much* bigger than needed (`sz >= n + HDR + 8`
  — leaving at least 8 bytes + a header for the remainder), split: the
  front part is the allocation (`size = n, free = 0`), the back part is a
  new free block (`size = sz - n - HDR, free = 1`). If it's only slightly
  bigger, *don't* split — take the whole block (the slack is internal
  fragmentation, cheaper than a tiny trailing free block).
- **Return `p + HDR`.** The pointer the caller gets is *after* the header;
  the header (with the size) is at `p`, i.e. `(returned ptr) - HDR`.

The `allocs_` counter is incremented per allocation and is what `meminfo`
prints as "kernel heap allocations" (Chapter 7). It's a *liveness* metric:
a growing count with no releases is a kernel leak.

## Release: coalesce forward

```cpp
void KHeap::release(u8* p) {
    if (!p || p < base || p >= base + KHEAP_BYTES) return;
    u8* h = p - HDR;
    if (h < base) return;
    if (!is_free(h)) {
        // coalesce forward
        u8* n = h + HDR + block_size(h);
        if (n < base + KHEAP_BYTES - HDR && is_free(n)) {
            u32 nsz = block_size(n) + HDR + block_size(h);
            write_hdr(n, 0, false);
            write_hdr(h, nsz, true);
        } else {
            write_hdr(h, block_size(h), true);
        }
    }
}
```

- **Bounds check.** `p` must be inside the heap and not within `HDR` of the
  start (so `h` is a valid header). A bad pointer is *ignored* (not
  "fixed") — the kernel heap is trusted, and a bad `release` is a kernel bug
  we want to *not* silently corrupt further.
- **`h = p - HDR`.** The header is just before the user bytes.
- **Already free?** If `is_free(h)` is set, this is a *double free* —
  ignore it (don't re-coalesce; that would corrupt the next block).
- **Coalesce forward.** If the *next* block (`n`) is free, merge: the merged
  block starts at `h` and has size `block_size(h) + HDR + block_size(n)`
  (the next block's header is *absorbed* into the merged region — its
  header bytes become part of the free space). Write the merged header at
  `h` (`free = 1`), and zero the next block's header size (so a future
  scan doesn't misread it). If the next block is *not* free, just mark `h`
  free.

> **Design decision. Coalesce *forward only*.** A full coalescer merges with
> both neighbors (the block before *and* the block after). We coalesce
> forward only, which means a `release` of a block whose *predecessor* is
> free does *not* immediately merge them — the merge happens when the
> *predecessor* is later released, or when a big enough allocation walks
> over it. The result is *more* small free blocks (fragmentation) than a
> two-sided coalescer, but: (a) the code is half as tricky (you only look
> *ahead*, never back), and (b) at 2 MB with first-fit, the fragmentation
> is bounded and harmless. This is the "good enough, and I can trace it"
> choice again — the same logic that picked a bitmap over a free list
> (Chapter 7). A real kernel would coalesce both ways (or use a buddy
> system); we'd pay in complexity for a speed we don't need.

> **Pitfall we hit — the `write_hdr` size vs. the `p += sz + HDR` stride.**
> The first version of `release`, when coalescing, wrote the merged header
> but *forgot* that the merged block's "next block" pointer (the stride a
> future `alloc` uses, `p += sz + HDR`) now spans the *absorbed* header.
> The symptom: after a few alloc/release cycles, `alloc` would walk past a
> merged block into the *middle* of a live block, misread its "header," and
> either OOM (return null) or hand out overlapping pointers. The forensics:
> a `meminfo` whose "kernel heap allocations" kept climbing while free
> memory *also* climbed (both true: the allocator was double-counting a
> region). The fix: when coalescing, the merged block's size must include
> the *next block's header* (`+ HDR` in `nsz`), because that header is now
> part of the merged free space, and the next *real* block starts after it.
> The `write_hdr(n, 0, false)` zeroes the absorbed header so it isn't
> mistaken for a live block. **When you merge two regions, the merged
> region's size must account for the header you just absorbed** — that
> `+ HDR` is the entire fix.

## What lives in the kernel heap

To make "the kernel heap" concrete, here is what allocates from it (all in
`syscall.cpp` and the network stack):

- **`File` objects.** `sc_open`, `open_dev`: `kheap.alloc(sizeof(File))`.
  A `File` is the VFS open-description (Chapter 6); it lives in the kernel
  heap because it is *kernel state* (refcounted, shared across fds and
  tasks), not user data.
- **Syscall staging buffers.** `sc_read`/`sc_write`: `kheap.alloc(n)` for
  the `n` bytes that cross the user/kernel boundary (Chapter 5). These are
  *temporary* — released at the end of the syscall. They are the kernel
  heap's highest-churn traffic.
- **Network buffers.** TCP segment receive buffers, socket buffers, the
  frame queues, ARP entries (Chapters 17–20). A TCP connection's
  receive window is a `kheap.alloc`'d buffer; it is released when the
  connection closes.
- **`DirEnt` arrays.** `sc_readdir` allocates a buffer to hold the
  directory entries it copies out (Chapter 15).

The *user's* heap (the `mmap`'d region) holds the program's own data (its
`std::string`s, its `u::` scratch buffer). The *kernel* heap holds the
kernel's *objects* (the `File`s, the `Socket`s, the staging buffers). They
are separate pools with separate allocators, and the separation is the
point: a user's `mmap` OOM (Chapter 8: the frame pool is empty, `SIGKILL`)
is *different* from a kernel heap OOM (`kheap.alloc` returns null, the
syscall returns `-E_NOMEM`). The OS can tell "the program ran out of *its*
memory" from "the *kernel* ran out of *its* memory" — and it does, in the
error it returns.

> **Run it.** `meminfo` reports "kernel heap allocations: N." Run a few
> commands (`ls`, `cat`, `ping`) and watch N. It should climb and settle —
> each command's syscall staging buffers are allocated and released, the
> `File`s for open files are allocated and (on close) released. A *leak*
> would show as N climbing without bound across many commands; the test
> suite has a test that runs a long script and asserts N is within a bound
> (Chapter 21). The kernel heap is *measurable*, and that's what makes a
> kernel leak a *testable* bug.

## The size: 2 MB

Why 2 MB for the kernel heap, when the machine has 32 MB? Because the
kernel's *steady-state* footprint is small: the `File`s, the socket structs,
the ARP table, and the *transient* syscall staging buffers (a `sc_read`
stages at most `0x100000` = 1 MB, but only *during* the call). 2 MB is
enough headroom for a handful of concurrent TCP receive buffers plus the
staging traffic, and small enough that a *kernel* leak is reachable in a
test (you can OOM the kernel heap in microseconds of host time, and the
test can assert the syscall returned `-E_NOMEM`). If the kernel heap were 16
MB, the "kernel ran out of memory" path would be nearly unreachable in a
test — and an untested OOM path is a bug with no guard.

> **Your move.**
> 1. Trace `alloc(16)` then `alloc(32)` then `release(the 16)` on a fresh
>    2 MB heap. Draw the block chain after each step (headers + sizes +
>    free-flags). Where is the 16-byte block after the `release`? Does it
>    coalesce with its neighbor? (It coalesces *forward* if the 32-byte
>    block's successor is free; the 16 is between the 32 and whatever was
>    after it, so it merges with the *next* free block, not the 32.)
> 2. Why does `alloc` return `nullptr` (not throw, not return a sentinel)
>    on OOM? What would the *syscall layer* do with a sentinel? (It would
>    have to distinguish "OOM" from "a real pointer" — `nullptr` is the
>    natural "no pointer" value, and the caller already checks `if (!p)`.)
> 3. What is *internal fragmentation*, and where does this allocator create
>    it? (The "don't split if only slightly bigger" branch: a 33-byte
>    request in a 40-byte free block takes the whole 40, leaving 7 bytes of
>    dead space that no future allocation can use. It's the price of not
>    creating a tiny trailing free block.)

Next: [Chapter 10 — Copy-on-write](ch10-copy-on-write.html).
