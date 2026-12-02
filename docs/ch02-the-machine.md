# Chapter 2 — Design the machine

Before any code runs, we have to decide what the machine *is*. On real
hardware these numbers are gifts from the chip vendor (4 KB pages on x86,
a 64-bit address space on the desktop parts). In our program every one of
them is a **design decision**, and each one constrains everything that
follows. This chapter is those decisions, written down in `src/types.h` —
the smallest file in the repo and the one you will reread most often.

## Integers, first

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
```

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
> (16 MB of heap, 2 MB of stack). We are deliberately *not* simulating
> `void*`-sized pointers: every virtual address in this OS fits in a `u32`,
> and you can watch them all on screen.

## The address map

Here is the user address space of every process in this OS. Learn this
picture; it appears in every memory chapter.

```
 4 GB
  |
0x04000000  ┌─────────────────────────┐   stack grows DOWN from here
            │   stack (2 MB window)   │   STACK_TOP = 0x04000000
0x03C00000  ├─────────────────────────┤   STACK_FLOOR = 0x03C00000
            │   (reserved)            │
0x03000000  ├─────────────────────────┤   data/scratch window (2 MB)
            │   data (mmap'd)         │
0x02000000  ├─────────────────────────┤
0x01000000  ├─────────────────────────┤   HEAP_LO: brk heap grows UP
            │   heap (16 MB max)      │   HEAP_MAX  = 0x02000000
0x00800000  ├─────────────────────────┤
0x00400000  ├─────────────────────────┤   TEXT_LO: program text,
            │   text/rodata           │   read-only, shared (TextPool)
            ├─────────────────────────┤
 0x00000000 └─────────────────────────┘  (unmapped; NULL)
```

```cpp
constexpr u32  PAGE      = 4096;             // page size
constexpr int  NPAGES    = 8192;             // 32 MB of physical frames
constexpr u32  PHYS_BYTES= NPAGES * PAGE;

constexpr u32  TEXT_LO   = 0x00400000;       // program text/rodata (read-only, shared)
constexpr u32  TEXT_MAX  = 0x00800000;
constexpr u32  HEAP_LO   = 0x01000000;       // brk heap grows up
constexpr u32  HEAP_MAX  = 0x02000000;       // 16 MB max heap
constexpr u32  STACK_TOP = 0x04000000;       // stack grows down from here
constexpr u32  STACK_FLOOR = 0x03C00000;     // 2 MB stack window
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
- **Stack at the top, growing down.** It lives in its own 2 MB window so a
  stack overflow can never collide with the heap — the two grow toward
  each other, and the gap between them is reserved, unmapped address space
  that faults if either side overruns. (Our programs do not actually push
  a C stack — coroutines carry their own frames on the host heap — but the
  *address-space discipline* of a stack window is part of the machine, and
  `ps` will show you the pages each process "owns.")
- **`PAGE = 4096`.** The real x86 page size. Our page tables are built to
  this exact number (the 12-bit offset in Chapter 8), so nothing else in
  the book is a multiple of 4096 by accident.

> **Design decision. 32 MB of RAM, 8192 frames.** `NPAGES * PAGE` = 32 MB,
> held in a `std::vector<u8>` on the host heap (Chapter 7). Why not 32 GB?
> Because the whole point of this book is that *you can reason about every
> byte*. 8192 frames means the free-frame bitmap is 128 bytes, `meminfo`
> fits on one line, and a whole-OS "out of memory" is reachable from a
> `mallbench` test in microseconds of host time.

## The PTE flag bits

A page-table entry (Chapter 8) needs a few status bits. We define them now,
in `types.h`, because the memory subsystem and the syscall layer both use
them:

```cpp
// PTE flag bits
constexpr u32 PTE_PRESENT = 1u << 0;   // a frame is mapped here
constexpr u32 PTE_WRITE   = 1u << 1;   // writes allowed
constexpr u32 PTE_USER    = 1u << 2;   // user-level access (vs kernel-only)
constexpr u32 PTE_COW     = 1u << 3;   // copy-on-write: shared until first write
```

`PTE_COW` deserves a preview: after `fork`, parent and child share physical
frames. A shared page is marked COW; the first *write* through the MMU
triggers a copy (Chapter 10). Real hardware does exactly this, and it is
the reason `fork` is cheap.

## Scheduling constants

```cpp
constexpr int  MAXFD     = 32;              // open files per process
constexpr int  NPRIORITY = 16;              // priority levels 0..15 (15 = highest)
constexpr int  QUANTA    = 8;               // scheduler slice (kernel entries per quantum)
constexpr int  NSIG      = 32;
```

- `MAXFD` — a process has a fixed 32-slot file-descriptor table (Chapter 14).
  `open` hands out the lowest free slot; `dup2` copies a slot. 32 is the
  same order of magnitude as a real `OPEN_MAX` on a small embedded system,
  and it makes "out of file descriptors" a *testable* event, not a myth.
- `NPRIORITY` — 16 priority levels, 15 highest. The scheduler keeps one FIFO
  queue per level (Chapter 4); 16 is enough for `nice` to have room in both
  directions.
- `QUANTA` — a task may make **8 kernel entries** (one entry = run from
  resume until the next `co_await` or termination) before the scheduler may
  rotate it off. That is our quantum. We count *kernel entries*, not
  instructions, because in a coroutine OS "how long did it run" is
  meaningless except in terms of how far it got between traps.
- `NSIG` — 32 signals, matching the Unix numbering in the next block.

## The signals

We copy the classic set and numbers (you will recognize `SIGKILL = 9`,
`SIGSEGV = 11`, `SIGPIPE = 13`):

```cpp
enum Sig : int {
    SIGHUP = 1, SIGINT = 2, SIGQUIT = 3, SIGILL = 4, SIGTRAP = 5,
    SIGIOT = 6, SIGBUS = 7, SIGFPE = 8, SIGKILL = 9, SIGUSR1 = 10,
    SIGSEGV = 11, SIGUSR2 = 12, SIGPIPE = 13, SIGALRM = 14, SIGTERM = 15,
    SIGCHLD = 17, SIGCONT = 18, SIGSTOP = 19, SIGTSTP = 20,
};
```

Signals are "async events directed at a process": the terminal's Ctrl+C
sends `SIGINT` to the foreground job, a parent kernel sends `SIGCHLD` when a
child dies, `SIGPIPE` fires when you write to a pipe whose reader is gone.
Chapter 13 builds the delivery machinery; for now they are just numbers.

## Process states

```cpp
enum TaskState : int {
    TASK_NEW = 0, TASK_READY, TASK_RUNNING, TASK_BLOCKED, TASK_ZOMBIE, TASK_DEAD
};
```

Draw this state machine and keep it pinned to your wall — every process
chapter is a walk on it:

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

Two derived states you will see in code: a "blocked reason" tells the
kernel *why* a task is asleep, so that the right waker can find it later:

```cpp
enum BlockReason : int {
    BLK_NONE = 0, BLK_CONSOLE, BLK_PIPE_RD, BLK_PIPE_WR, BLK_WAITPID,
    BLK_SOCKET, BLK_ACCEPT, BLK_CONNECT, BLK_NAP, BLK_ARP, BLK_PING
};
```

## The syscall numbers: the ABI

This is the contract between userland and kernel — the *application binary
interface*. On a real OS it is "which number goes in register X, which
argument in which register." Here it is an enum, but the discipline is the
same: **once a number means something, it may never mean anything else.**

```cpp
enum Sysnum : u32 {
    SYS_READ = 1, SYS_WRITE, SYS_OPENF, SYS_CLOSE, SYS_LSEEK, SYS_PIPE, SYS_FORK,
    SYS_EXECVE, SYS_WAITPID, SYS_EXIT, SYS_GETPID, SYS_GETPPID, SYS_KILL,
    SYS_NICE, SYS_MMAP, SYS_MUNMAP, SYS_YIELD, SYS_NANOSLEEP, SYS_GETTIME,
    SYS_MKDIR, SYS_RMDIR, SYS_UNLINK, SYS_RENAME, SYS_STAT, SYS_GETCWD,
    SYS_CHDIR, SYS_READDIR, SYS_UNAME, SYS_SOCKET, SYS_BIND, SYS_LISTEN,
    SYS_ACCEPT, SYS_CONNECT, SYS_SEND, SYS_RECV, SYS_PING, SYS_RESOLVE,
    SYS_SIGNAL, SYS_NETINFO, SYS_PS, SYS_MEMINFO, SYS_FORKPREP,
    SYS_SET_CHILD, SYS_DUP2, SYS_PUTSTR, SYS_COPYIN, SYS_COPYOUT,
    SYS_MAX
};
```

Read that list as the *curriculum* of the book: `READ/WRITE/OPENF`
(Ch. 6, 14), `FORK/EXECVE/WAITPID` (Ch. 11–13), `MMAP/MUNMAP` (Ch. 8),
`MKDIR/…/RENAME` (Ch. 15), `SOCKET/…/RECV` (Ch. 20), `PING/RESOLVE`
(Ch. 18), `SIGNAL` (Ch. 13). `PS`, `MEMINFO`, `NETINFO` are the introspection
calls that power the `ps`/`meminfo`/`netstat` programs. The full table with
signatures is [Appendix A](appendix-a-syscalls.html).

Note the last five: `FORKPREP`, `SET_CHILD`, `DUP2`, `PUTSTR`,
`COPYIN/COPYOUT`. Those are our *internal* plumbing (staging fork+exec,
registering a child policy, the memory-safety cop for pointers). A real OS
hides equivalent machinery inside the kernel; we expose it as syscalls
because in this OS, "kernel-internal" and "syscall" are the same box.

## The error convention

```cpp
enum Errno : int {
    E_OK = 0, E_PERM = 1, E_NOENT = 2, E_INTR = 4, E_IO = 5, E_NOEXEC = 8, E_BADF = 9,
    E_NOMEM = 12, E_ACCES = 13, E_EXIST = 17, E_NOTDIR = 20, E_ISDIR = 21,
    E_NOSPC = 28, E_ROFS = 30, E_PIPE = 32, E_NOSYS = 38, E_ADDRINUSE = 98,
    E_TIMEDOUT = 110, E_CONNREFUSED = 111, E_NOTCONN = 113
};
```

These are the real Unix errnos (kept in their real values — `E_NOENT = 2`,
`E_BADF = 9` — so the code reads like the OSes you have used). And now, the
single most important convention in this codebase:

> **Design decision. Negative-errno returns.** Every kernel function that
> can fail returns **0 on success and `-errno` on failure**. `open()` of a
> missing file returns `-E_NOENT` = `-2`, not `2`. The syscall wrappers pass
> the negative value straight through to user space, where `r.i < 0` means
> "failed" and `-r.i` is the errno.
>
> Why negative? Because `+2` is a *valid file descriptor* (fd 2 = stderr).
> If `open` failed with `E_NOENT` but returned `+2`, user code would
> happily "use" the console as if it were the file it asked for. Making
> failure negative makes it **impossible to mistake a failure for a
> success of a small positive value**. (We made the mistake once anyway —
> with a double negation. See [Chapter 20](ch20-sockets-httpd-wget.html) for
> the full horror story; it is the best bug in this book.)

One sentinel lives in `task.h`, not the errnos, because it is not an error
at all:

```cpp
// task.h
struct SResult { s64 i; u8* p; };
// pending-value sentinel: a blocking syscall has no result yet.
constexpr s64 SC_BLOCKED = -32000;
```

`SResult` is the universal syscall return: a signed 64-bit primary value
(byte count, fd, pid, errno…) plus a rarely-used pointer. `SC_BLOCKED` is
the "third value" a syscall can return — **not success, not failure, but
*still waiting***. Chapter 5 explains what the kernel does with it.

> **Your move.**
> 1. Draw the address map from memory, including the exact boundaries.
> 2. `grep` `types.h` for every `constexpr` and write one line for each:
>    "this number decides that ___". (You should be able to, after this
>    chapter.)
> 3. In the state machine above, find the edge you have not seen yet:
>    RUNNING → BLOCKED *and back* without any wake. (It is the quantum
>    edge, and it is Chapter 4's business.)

Next: [Chapter 3 — The process control block](ch03-the-pcb.html).
