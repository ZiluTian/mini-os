# Build your own OS

*A hands-on build of a working operating system in C++20 — from your first
context switch to HTTP over a virtual ethernet.*

---

## This is not a textbook

Most OS books show you a picture of the process table and say "and this is
how it works." This book is different: **we build the operating system
together, in your terminal, one design decision at a time.**

Every chapter is a stage of the build. It starts with the problem you are
actually facing ("how does a process block on a read?" "what does fork copy?"),
weighs the options the way you would have to, then writes the code — the same
code that ships in this repository, in `src/` — and runs it. When we hit a
bug (we hit a *lot* of bugs), you see the symptom, the forensics, and the fix,
because those are the most instructive moments of building an OS and no
textbook can manufacture them.

By the end of the book you will have built and run:

- a kernel that **boots, schedules, and powers off**;
- **processes** — C++20 coroutines with real PCBs, fork/exec/wait, zombies,
  signals, priorities;
- **memory** — 32 MB of simulated RAM, two-level page tables, demand paging,
  copy-on-write fork, a refcounted shared-text pool, a first-fit kernel heap;
- **a filesystem** — a Unix-style on-disk format (superblock, inodes,
  bitmaps, direct + indirect blocks) plus a RAM `tmpfs`, mounted at boot;
- **I/O** — a virtual file system with vtables, a console with a real input
  ring, pipes with blocking semantics;
- **networking** — a virtual ethernet cable, ARP, IPv4, ICMP, UDP, a full
  TCP stack (handshake, retransmission, shutdown), a `httpd`, and a `wget`;
- **a shell** — pipelines, `< > >>` redirection, background jobs, Ctrl+C.

… and a test suite of 42 tests that proves it all works, including the three
real bugs that only the test suite caught.

## Who this book is for

Undergraduates, and anyone else, with some C++ (pointers, structs, vectors)
and no prior OS background. Coroutines are taught from zero in Chapter 1 —
that is the one genuinely new language feature, and it turns out to be the
perfect tool for the job.

You will need:

- CMake and a C++20 compiler (the book and the repo target MSVC on
  Windows; clang and gcc work too);
- a text editor and a terminal;
- curiosity and about 30 unhurried hours.

## How to use this book

The repo is the build you are following along with. Clone it, then build
with the generator your platform has — the book shows both:

*Windows (Visual Studio generator):*

```bat
git clone https://github.com/ZiluTian/mini-os.git
cd mini-os
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release -- /m
```

*Ubuntu (Unix Makefiles generator, gcc or clang):*

```
git clone https://github.com/ZiluTian/mini-os.git
cd mini-os
cmake -B build -G "Unix Makefiles"
cmake --build build
```

Two executables come out of the build:

- `build\Release\mini-os.exe` (Windows) / `build/mini-os` (Linux) — the
  operating system itself;
- `build\Release\mini-os-tests.exe` (Windows) / `build/mini-os-tests`
  (Linux) — the test suite.

**Keep a terminal open.** Chapters frequently say *run this*, and the output
is part of the lesson. `scripts\demo.ps1` boots the OS on a scripted session
you can watch; `scripts\run-tests.ps1` builds and runs the suite.

**How to read the code.** The book and the repo are the same build: you
are following along in *one* tree, and it compiles at the end of every
chapter — the chapters are applied in order. Two kinds of snippet appear:

- **A file to write.** Either a complete new file (shown in full the first
  time you create it) or an exact diff against the file you already have —
  "the struct grows with the seam". Apply it, and the tree still compiles.
- **A map.** Final-state code shown early as a preview — the whole `Task`
  struct in Chapter 3, for example, before most of its members exist.
  Maps are labeled as such: read them, do not type them.

Files grow the way `Options` grows (Chapter 1): a constant or a member
arrives in the chapter whose code first needs it, and the chapter tells
you which file it lands in. Code is quoted from `src/`; when a chapter
defers a block, a later chapter writes it down — nothing is introduced
twice, and nothing you are asked to type is missing an include.

## The construction order

**Start at [Chapter 1 — The deal](ch01-the-deal.html).** The construction
order, part by part:

| Part | Chapters | What you will build |
| --- | --- | --- |
| **I. Skeleton** | [1. The deal](ch01-the-deal.html) · [2. The machine](ch02-the-machine.html) · [3. The PCB](ch03-the-pcb.html) · [4. The run loop](ch04-the-run-loop.html) · [5. The syscall trap](ch05-the-syscall-trap.html) · [6. The console & blocking](ch06-the-console-and-blocking.html) | an empty machine, the first process, the kernel loop, the trap, a blocking console |
| **II. Memory** | [7. Physical memory](ch07-physical-memory.html) · [8. The MMU](ch08-the-mmu.html) · [9. The kernel heap](ch09-the-kernel-heap.html) · [10. Copy-on-write](ch10-copy-on-write.html) | 32 MB of RAM, page tables, `mmap`/`munmap`, COW fork, shared text |
| **III. Processes** | [11. fork](ch11-fork.html) · [12. exec](ch12-exec.html) · [13. wait & signals](ch13-wait-and-signals.html) | fork/exec/waitpid, zombies, SIGKILL/SIGINT/SIGCHLD |
| **IV. I/O** | [14. The VFS](ch14-the-vfs.html) · [15. The filesystem](ch15-the-filesystem.html) · [16. The shell](ch16-the-shell.html) | vtables, pipes, a Unix-style disk format, `/tmp`, `/bin/sh` |
| **V. Network** | [17. The wire](ch17-the-wire.html) · [18. Ping & UDP](ch18-ping-and-udp.html) · [19. TCP](ch19-tcp.html) · [20. Sockets, httpd, wget](ch20-sockets-httpd-wget.html) | ethernet, ARP, IP, ICMP, UDP, TCP, an HTTP server and client |
| **VI. The rest** | [21. Testing an OS](ch21-testing-an-os.html) · [22. Your own program](ch22-your-own-program.html) · [23. From simulation to silicon](ch23-from-simulation-to-silicon.html) | the 42-test suite, the three real bugs, writing a new program, the honest limits of the simulation |

Appendices: [**A** — the syscall table](appendix-a-syscalls.html) ·
[**B** — wire formats](appendix-b-wire-formats.html) ·
[**C** — the disk format](appendix-c-disk-format.html).

## Callouts you will see

> **Design decision.** …the point where the build forks and we choose a path,
> with the alternatives we rejected and why.

> **Pitfall we hit.** …a real bug from this build: symptom, forensics, fix.

> **Your move.** …an exercise. Do it before the next chapter; most of them
> break the OS in exactly the way the following section explains.

> **Run it.** …a command, and the output you should see.

> **C++ note.** …a language feature you may not have seen yet — variadic
> arguments, `std::condition_variable`, the innards of a coroutine —
> explained just-in-time, at the first use. Enough to read this chapter's
> code; the deep dive, if there is one, comes later.

---

*Chapters live in this directory: `ch01-…` through `ch23-…`, then
`appendix-a/b/c`.*
