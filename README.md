# mini-os

A tiny operating system written in C++20 that runs on the host machine. It
boots a kernel, schedules its own processes, manages its own memory, mounts a
filesystem, and talks TCP/UDP/IP over a virtual ethernet cable — all of it
simulated in a single user-mode process, all of it in this repository.

Everything you would expect a real OS to provide is here, just simulated:

- **Processes** — fork/exec, pipes, background jobs, `waitpid`, zombies,
  priority + nice, preemption with a 100 Hz tick and time quanta.
- **Memory** — a 32 MB physical pool, per-process 4 GB page tables (two
  level), copy-on-write fork, a ref-counted shared-text pool for `/bin`, a
  first-fit kernel heap, `mmap`/`munmap` against the MMU.
- **Filesystem** — a Unix-style disk filesystem (superblock, inode table,
  block/inode bitmaps, directories, rename, links) on an 8 MB image, a
  RAM-backed `tmpfs` at `/tmp`, and `/dev/console` + `/dev/null`.
- **Networking** — a virtual ethernet cable with two NICs (192.168.1.1 and
  192.168.1.2), ARP, IPv4, ICMP, UDP, and a full TCP stack (both a client
  and a server), plus a built-in `httpd` and `wget`. The second "machine"
  (192.168.1.2) is a remote-host simulation that answers pings, UDP echo,
  and serves its own HTTP page over the cable.
- **Shell + userland** — `/bin/sh` with builtins, pipelines, redirection
  (`<`, `>`, `>>`), background jobs (`&`), signals (Ctrl+C kills the
  foreground job), and 21 user programs in `/bin`.

Processes are C++20 coroutines: a "syscall" is a `co_await`, and the kernel
is the only thing that ever resumes a process. See [DESIGN.md](DESIGN.md)
for the full architecture.

## The book

This repository is the build you follow along with in **["How to Write
Your Own OS"](book/README.md)** — a book that builds this exact operating
system chapter by chapter, from the first context switch to HTTP over a
virtual ethernet, from the *designer's* point of view. If you are new to
operating systems, start there: every design decision in `src/` is argued
in a chapter, and every pitfall the build hit (three of which only the
test suite caught) is written up with its symptom, forensics, and fix.

The book lives in [`book/`](book/README.md): 23 chapters in six parts
(skeleton, memory, processes, I/O, network, the rest), plus appendices for
the syscall table, the wire formats, and the on-disk filesystem format.

It is also published as a website: **[How to Write Your Own OS — the book
online](https://ZiluTian.github.io/mini-os/)** (23 chapters + appendices,
previous/next navigation, syntax highlighting). The site is generated from
`book/` by `scripts\publish-pages.ps1` into `docs/`, and deployed by
GitHub Pages from `main:/docs`.

## Building

Requires CMake and the Visual Studio 2022 (v143) C++ toolchain on x64.

```bat
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release -- /m
```

This produces:

- `build\Release\mini-os.exe` — the OS
- `build\Release\mini-os-tests.exe` — the test suite (Debug builds the
  same, with the debug CRT)

Or use the helper scripts (which build if needed):

```powershell
scripts\run-tests.ps1            # build Release + run all tests
scripts\run-tests.ps1 -Config Debug
scripts\demo.ps1                 # build Release + boot the scripted demo
```

## Running

Interactive shell (type `help` inside; Ctrl+C kills the foreground job,
Ctrl+D or `exit` powers off):

```bat
build\Release\mini-os.exe
```

Run a scripted session (one shell command per line, fed "typed-in" at
~8 lines/second — a good way to watch the OS work):

```bat
build\Release\mini-os.exe --disk disk\demo.img --script scripts\demo-script.txt --ticks 20000
```

Format a disk image:

```bat
build\Release\mini-os.exe mkfs disk\disk.img
```

Options:

| option | meaning |
| --- | --- |
| `--disk PATH` | disk image path (default `disk\disk.img`; `ram` = no disk) |
| `--script FILE` | feed shell commands from FILE instead of the keyboard |
| `--ticks N` | watchdog: power off after N ticks (default 0 = off) |
| `--quiet` | suppress the boot banner and shutdown chatter |

## The test suite

`mini-os-tests` runs 42 tests: filesystem unit tests, MMU/COW tests,
scheduler and fork/exec tests, a disk persistence round-trip, and
booted-kernel integration tests (shell pipelines, ping, UDP echo, an
HTTP loopback and a 404, a multi-process stress run, ...). Every test boots
a full kernel deterministically (no host threads, ticks synthesized) and
asserts on console output and kernel state.

```powershell
scripts\run-tests.ps1                # all tests
scripts\run-tests.ps1 -Filter httpd  # only tests whose name contains "httpd"
```

A passing run ends with:

```
42 test(s) run, 0 failure(s)
```

## Shell quick tour

```
mini-os:/$ ls /                     bin/ dev/ etc/ www/
mini-os:/$ ps                       PID PPID PRIO COMMAND ST TICKS PAGES
mini-os:/$ echo hi > /tmp/f.txt
mini-os:/$ echo more >> /tmp/f.txt
mini-os:/$ cat /tmp/f.txt
mini-os:/$ stress 4                 fork 4 workers, wait, report
mini-os:/$ ping 192.168.1.2         ICMP echo over the virtual cable
mini-os:/$ httpd 8080 &             background job
mini-os:/$ wget http://127.0.0.1:8080/
  +------------------------------------+
  |  hello from /www on the MIN-OS    |
  ...
mini-os:/$ exit                     kills all children, powers off
```

## Repository layout

```
CMakeLists.txt        build (two targets: mini-os, mini-os-tests)
src/                  kernel + userland
  types.h             integer types, address map, errno, syscall numbers
  kernel.{h,cpp}      boot, run loop, signals, MMU fault handling, tick
  memory.{h,cpp}      PhysMem, PageTable, KHeap, TextPool
  process.{h,cpp}     fork/exec/waitpid, MPB1 binaries, /bin population
  task.h              the PCB (Task) + the coroutine machinery
  syscall.cpp         syscall dispatch (read/write/open/sockets/...)
  fs.{h,cpp}          VFS (File/VOps/Device), UnixFs, tmpfs, /dev
  net.{h,cpp}         NIC, ARP, IPv4, ICMP, UDP, TCP (our side)
  net_remote.cpp      the other machine: its TCP/HTTP/ICMP/UDP
  drivers.cpp         console + keyboard
  shell.cpp           /bin/sh
  programs.cpp        /bin user programs (cat, ps, ping, httpd, ...)
  u.h                 userland "libc": helper coroutines over syscalls
  main.cpp            host entry point (boot, mkfs, --script, ...)
tests/                42 tests + the Booted-kernel harness
scripts/              demo.ps1, run-tests.ps1, demo-script.txt, publish-pages.ps1
book/                 "How to Write Your Own OS" — the 23-chapter book (source of truth)
pages/                GitHub Pages site scaffolding (_config.yml, _layouts/)
docs/                 generated Pages site (Jekyll input); regenerate with scripts\publish-pages.ps1
disk/                 disk images (created on first run)
build/                CMake output
```
