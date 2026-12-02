# Chapter 2 — Design the machine

Before any code runs, we have to decide what the machine *is*. On real
hardware these numbers are gifts from the chip vendor (4 KB pages on x86,
a 64-bit address space on the desktop parts). In our program every one of
them is a **design decision**, and each one constrains everything that
follows. This chapter is those decisions, written down in `src/types.h` —
the smallest file in the repo and the one you will reread most often.

## What you will write in this chapter

One file: `src/types.h` — and only its *core*: the exact-size integers,
the address type, and the machine's geometry. The final file also holds
the page-table flag bits, the 47 syscall numbers, the errnos, the signal
list, and the scheduling constants, but each of those blocks arrives in
the chapter whose code first uses it — the same rule as `Options` in
Chapter 1: a line of code shows up where its reason becomes obvious. What
follows is the *design* of those deferred blocks, so their names mean
something when they arrive; you will not type them yet.

As of the end of this chapter, `types.h` compiles on its own and contains
exactly what the next two chapters need:

```cpp
// types.h - fundamental types and machine constants for Mini-OS
#pragma once
#include <cstdint>
#include <cstddef>

using u8   = uint8_t;
using u16  = uint16_t;
using u32  = uint32_t;
using u64  = uint64_t;
using s8   = int8_t;
using s16  = int16_t;
using s32  = int32_t;
using s64  = int64_t;

using va_t = u32;   // virtual address (32-bit user address space)

// simulated machine geometry
constexpr u32  PAGE      = 4096;            // page size
constexpr int  NPAGES    = 8192;            // 32 MB of physical frames
constexpr u32  PHYS_BYTES= NPAGES * PAGE;

// per-process user address space (32-bit, 4 GB)
constexpr u32  TEXT_LO   = 0x00400000;      // program text/rodata (read-only, shared)
constexpr u32  TEXT_MAX  = 0x00800000;
constexpr u32  HEAP_LO   = 0x01000000;      // brk heap grows up
constexpr u32  HEAP_MAX  = 0x02000000;      // 16 MB max heap
constexpr u32  STACK_TOP = 0x04000000;      // stack grows down from here
constexpr u32  STACK_FLOOR = 0x03C00000;    // 4 MB stack window
```

> **C++ note.** `using u8 = uint8_t;` is a *type alias*: from that line on,
> `u8` and `uint8_t` name the same type and the compiler treats them as
> interchangeable. `<cstdint>` supplies the exact-width types — the same
> width on every platform, unlike `int`, whose size the compiler is free to
> pick. And `constexpr` means *compile-time constant*: the value is folded
> into the code wherever it is used — no storage, no load; the name is a
> compile-time alias for the number.

The rest of the file grows on schedule:

| block | arrives in |
| --- | --- |
| `TaskState`, `BlockReason` — the state machine below, as enums | [Chapter 4](ch04-the-run-loop.html) |
| `QUANTA`, `NPRIORITY` — the scheduler's slice and 16 priority levels | [Chapter 4](ch04-the-run-loop.html) |
| `Errno` — the numbers behind the negative-errno convention (the tick handler already needs one: the ping timeout) | [Chapter 4](ch04-the-run-loop.html) |
| `SResult`, `SC_BLOCKED` — the syscall result, and the "still waiting" sentinel | [Chapter 4](ch04-the-run-loop.html) |
| `Sysnum` — the 47 syscall numbers, the ABI | [Chapter 5](ch05-the-syscall-trap.html) |
| `PTE_PRESENT`, `PTE_WRITE`, `PTE_USER`, `PTE_COW` — page-table flag bits | [Chapter 8](ch08-the-mmu.html) |
| `Sig`, `NSIG` — the signal numbers | [Chapter 13](ch13-wait-and-signals.html) |
| `MAXFD` — the width of the file-descriptor table | [Chapter 14](ch14-the-vfs.html) |

## Integers, first

An OS lives in a world of exact byte counts, so "int whose size depends on
the platform" is not acceptable: `u32` is a 32-bit unsigned integer, *full
stop*. And `va_t = u32` is the first big decision:

> **Design decision. 32-bit user addresses.** A real desktop OS gives each
> process 48+ bits of address space. We give ours 32 — 4 GB per process.
> Why? Because we are going to build a *two-level* page table (Chapter 8)
> with 10 bits per level, and 10+10+12 = 32. A 32-bit VA is the largest
> address space a two-level 10/10/12 table can cover, and two levels is
> small enough to hold in your head: one loop to find the directory, one to
> find the page table entry. 4 GB is also plenty for what our programs do
> (16 MB of heap, a 4 MB data window, 4 MB of stack). We are deliberately
> *not* simulating
> `void*`-sized pointers: every virtual address in this OS fits in a `u32`,
> and you can watch them all on screen.

## The address map

Here is the user address space of every process in this OS. Learn this
picture; it appears in every memory chapter.

```
 4 GB
  |
0x04000000  ┌─────────────────────────┐   stack grows DOWN from here
            │   stack (4 MB window)   │   STACK_TOP = 0x04000000
0x03C00000  ├─────────────────────────┤   STACK_FLOOR = 0x03C00000
            │   data (4 MB)           │   scratch window: demand-mapped
0x03000000  ├─────────────────────────┤   on first touch
            │   (reserved, unmapped)  │
0x02000000  ├─────────────────────────┤   HEAP_MAX
            │   heap (16 MB max)      │   brk heap grows UP
0x01000000  ├─────────────────────────┤   HEAP_LO
            │   (reserved, unmapped)  │
0x00800000  ├─────────────────────────┤   TEXT_MAX
            │   text/rodata (4 MB)    │   read-only, shared (TextPool)
0x00400000  ├─────────────────────────┤   TEXT_LO
  0x00000000 └─────────────────────────┘  (unmapped; NULL)
```

Walk through the design logic, because it is the same logic a real OS
kernel uses:

- **Text at the bottom, read-only, shared.** The program's code and
  constant data are mapped read-only. "Read-only" is not a courtesy here —
  it is enforced by the MMU (Chapter 8): a write to a text page delivers a
  SIGSEGV and kills the process. "Shared" means every process running,
  say, `cat` maps the *same physical frames* for `cat`'s text (Chapter 10).
  That is how real OSes get away with 50 processes running bash with 50
  megabytes of RAM instead of 50 copies of bash.
- **Heap grows up from `HEAP_LO`.** `mmap` hands out pages from here and
  moves a cursor (`heap_brk`) forward. 16 MB is a deliberately small
  ceiling: the whole machine only has 32 MB of physical RAM, and we want a
  single misbehaving process to be able to *hit the wall*, not to quietly
  starve the kernel.
- **Stack at the top, growing down.** It lives in its own 4 MB window so a
  stack overflow can never collide with anything: below it sit the data
  window and a reserved, unmapped gap down to the heap, and an overrun
  faults instead of silently clobbering. (Our programs do not actually
  push a C stack — coroutines carry their own frames on the host heap —
  but the *address-space discipline* of a stack window is part of the
  machine, and `ps` will show you the pages each process "owns.")
- **The data window: a second writable pool.** Any touch of
  `0x03000000–0x03C00000` demand-maps a fresh zeroed page, exactly as the
  heap does — a second pool of writable frames, separate from the brk
  heap, for a program's scratch data (Chapter 8 shows the fault path that
  makes both pools work).
- **`PAGE = 4096`.** The real x86 page size. Our page tables are built to
  this exact number (the 12-bit offset in Chapter 8), so nothing else in
  the book is a multiple of 4096 by accident.

> **Design decision. 32 MB of RAM, 8192 frames.** `NPAGES * PAGE` = 32 MB,
> held in a `std::vector<u8>` on the host heap (Chapter 7). Why not 32 GB?
> Because the whole point of this book is that *you can reason about every
> byte*. 8192 frames means the free-frame bitmap is 128 bytes, `meminfo`
> fits on one line, and a whole-OS "out of memory" is reachable from a
> `mallbench` test in microseconds of host time.

## Process states

```
                fork
                  |
                  v
             +--------+   enqueue   +--------+   next_task    +----------+
             |  NEW   | ----------> |  READY | --------------> | RUNNING |
             +--------+             +--------+                +----------+
                                                 ^  ^                 |
                    wake (data arrived,         |  |  blocked        | signal
                    sleep expired, ...)         |  |                 | (SIGKILL/SEGV)
                +----------+   deplete quantum |  |        +---------v-----+
                | BLOCKED  | <-----------------+  |        |     ZOMBIE   |
                +----------+   (syscall        |  +----- reclaim --------+
                |                 with no          | waitpid (parent)    |
                |                 result yet)      |                     |
                +---------------------------------+---------------------+
                                                      ^ waitpid collect
                                                      |
                                               +------+-----+
                                               |  DEAD    |   (slot reclaimable)
                                               +----------+
```

Draw this state machine and keep it pinned to your wall — every process
chapter is a walk on it:

- **NEW → READY** — `fork` (Chapter 11) or a wake puts a task on the ready
  queue of its priority level.
- **READY → RUNNING** — the run loop's `next_task()` (Chapter 4) picks it.
- **RUNNING → BLOCKED** — a syscall that cannot complete (empty read, no
  child exited, no network data) puts the task to sleep. *Blocked means
  "I will not run again until something specific happens"* — and the
  "something" is a `wake_task()` call from a device, the timer, or another
  process.
- **RUNNING → ZOMBIE** — the process exited but its parent has not
  `waitpid`'d yet. The PCB (its PID, exit code, parent link) must survive;
  the address space and coroutine are already gone.
- **ZOMBIE → DEAD → (slot freed)** — the parent collects the exit status,
  and the slot becomes reusable. If the parent is already gone, the kernel
  reaps the orphan (Chapter 13).

The states above get their C++ forms — the `TaskState` and `BlockReason`
enums — in [Chapter 4](ch04-the-run-loop.html), when the run loop first
reads and writes them. `BlockReason` matters because a blocked task must
tell the kernel *why* it is asleep (`BLK_CONSOLE`, `BLK_NAP`,
`BLK_PING`, …), so that the right waker — the device, the timer, the
parent process — can find it later.

## The rest of types.h, before you need it

A fast tour of the blocks the table above defers — the *why* of each, so
the names are not strangers when they arrive:

**The PTE bits (Chapter 8).** Four status bits on every page-table entry:
present, writable, user-accessible, and copy-on-write. `PTE_COW` deserves
a preview now: after `fork`, parent and child share physical frames; a
shared page is marked COW, and the first *write* through the MMU triggers
a copy (Chapter 10). Real hardware does exactly this, and it is the reason
`fork` is cheap.

**The scheduling constants (Chapters 4 and 14).** `QUANTA = 8`: a task may
make **8 kernel entries** (one entry = run from resume until the next
`co_await` or termination) before the scheduler may rotate it off — that
is our quantum. We count *kernel entries*, not instructions, because in a
coroutine OS "how long did it run" is meaningless except in terms of how
far it got between traps. `NPRIORITY = 16`: one FIFO ready queue per
priority level (15 = highest); 16 is enough for `nice` to have room in
both directions. `MAXFD = 32`: a fixed 32-slot file-descriptor table per
process — the same order of magnitude as a real `OPEN_MAX` on a small
embedded system, and it makes "out of file descriptors" a *testable*
event, not a myth.

**The signals (Chapter 13).** The classic Unix set, kept in their real
numbers (`SIGKILL = 9`, `SIGSEGV = 11`, `SIGPIPE = 13`). Signals are
"async events directed at a process": the terminal's Ctrl+C sends
`SIGINT` to the foreground job, the kernel sends `SIGCHLD` when a child
dies, `SIGPIPE` fires when you write to a pipe whose reader is gone.
Chapter 13 builds the delivery machinery; until then they are just
numbers.

**The syscall numbers (Chapter 5).** The ABI — the contract between
userland and kernel: **once a number means something, it may never mean
anything else.** Read the 47 names as the *curriculum* of the book:
`READ/WRITE/OPENF` (Ch. 6, 14), `FORK/EXECVE/WAITPID` (Ch. 11–13),
`MMAP/MUNMAP` (Ch. 8), `MKDIR/…/RENAME` (Ch. 15), `SOCKET/…/RECV`
(Ch. 20), `PING/RESOLVE` (Ch. 18), `SIGNAL` (Ch. 13); `PS`, `MEMINFO`,
`NETINFO` are the introspection calls that power the `ps`/`meminfo`/
`netstat` programs. The full table with signatures is
[Appendix A](appendix-a-syscalls.html). Note the last five — `FORKPREP`,
`SET_CHILD`, `DUP2`, `PUTSTR`, `COPYIN/COPYOUT`: our *internal* plumbing
(staging fork+exec, registering a child policy, the memory-safety cop for
pointers), exposed as syscalls because in this OS, "kernel-internal" and
"syscall" are the same box.

**The syscall result (Chapter 4).** `SResult` is the universal syscall
return: a signed 64-bit primary value (byte count, fd, pid, errno…) plus
a rarely-used pointer. `SC_BLOCKED` is the "third value" a syscall can
return — **not success, not failure, but *still waiting***. Chapter 5
explains what the kernel does with it.

**The errnos (Chapter 4).** The real Unix values — `E_NOENT = 2`,
`E_BADF = 9` — kept in their real numbers so the code reads like the OSes
you have used. They arrive early because the tick handler already returns
one (the ping timeout, `-E_TIMEDOUT`); the syscall trap (Chapter 5) makes
the rest of the set working. And with them, the single most important
convention in this codebase:

> **Design decision. Negative-errno returns.** Every kernel function that
> can fail returns **0 on success and `-errno` on failure**. `open()` of a
> missing file returns `-E_NOENT` = `-2`, not `2`. The syscall wrappers
> pass the negative value straight through to user space, where `r.i < 0`
> means "failed" and `-r.i` is the errno.
>
> Why negative? Because `+2` is a *valid file descriptor* (fd 2 = stderr).
> If `open` failed with `E_NOENT` but returned `+2`, user code would
> happily "use" the console as if it were the file it asked for. Making
> failure negative makes it **impossible to mistake a failure for a
> success of a small positive value**. (We made the mistake once anyway —
> with a double negation. See [Chapter 20](ch20-sockets-httpd-wget.html) for
> the full horror story; it is the best bug in this book.)

> **Your move.**
> 1. Draw the address map from memory, including the exact boundaries.
> 2. `grep` `types.h` for every `constexpr` and write one line for each:
>    "this number decides that ___". (You should be able to, after this
>    chapter.)
> 3. In the state machine above, find the edge you have not seen yet:
>    RUNNING → BLOCKED *and back* without any wake. (It is the quantum
>    edge, and it is Chapter 4's business.)

Next: [Chapter 3 — The process control block](ch03-the-pcb.html).
