# mini-os — design notes

## 1. The big picture

mini-os simulates a complete operating system inside one host process. The
host (Windows x64, MSVC) provides nothing but a thread runtime: the OS has
its own physical memory, its own page tables, its own scheduler, its own
filesystem, and its own network — none of it touches the host OS's memory,
file, or socket interfaces. The only host primitives used are:

- a `std::thread` for the 100 Hz tick and (in interactive mode) the keyboard,
- `_getch()` for real keyboard input,
- `FILE*` I/O to load/save the disk image,
- a memory-mapped console: all kernel/user output goes through a `Sink`
  interface (host stdout, or an in-memory buffer for tests).

The OS boots, runs a shell (pid 1), and powers off. "Power off" means the
run loop has nothing left to do; `Kernel::run()` then returns.

## 2. Processes are coroutines

This is the central design decision. An OS process is a C++20 coroutine;
the kernel's run loop is the only entity that ever resumes one.

```
user code            kernel
  |                    |
  |  co_await os::open(path, flags)
  |------------------->|   SyscallAwaiter::await_suspend:
  |  (suspended)       |     record (syscall, args) on the Task,
  |                    |     sc_pending = true, suspend
  |                    |   dispatch(): run sc_open, get SResult
  |                    |   task->pending = result
  |<-------------------|   resume the coroutine;
  |  SResult r = ...   |   await_resume() reads promise().value
  v                    v
```

The pieces:

- `TaskCo` (src/task.h) — a wrapper around `std::coroutine_handle<TaskPromise>`
  with an `own` (the Task) and an awaiter protocol (`await_ready` is always
  false: the kernel decides when a coroutine runs).
- `TaskPromise` — `value` is the resume channel (the kernel writes
  `Task::pending` into it just before `resume()`); `ret` is the `co_return`
  value; `parent` links a helper coroutine back to the coroutine that
  `co_await`ed it.
- `SyscallAwaiter` — every `os::*` call goes through it: it copies the
  syscall number + 4 arguments onto the Task and suspends. The kernel
  dispatches (`Kernel::dispatch`), stores the result, and resumes.

The run loop (src/kernel.cpp, `Kernel::run`) is a plain `for(;;)` over the
ready queues:

1. pick the next runnable Task (preempted when its quantum expires),
2. deliver pending signals,
3. if `exec_co` is staged, swap in the new program's coroutine (execve),
4. resume the innermost suspended coroutine (`drive`),
5. inspect what happened:
   - still running and `sc_pending` → dispatch the awaited syscall, then
     loop (a process can make several syscalls per kernel entry);
   - still running, parked in a *helper* → the kernel will start the
     helper next step;
   - the coroutine finished and it was a helper → `helper_result = ret`,
     destroy the helper frame, resume the parent;
   - the top-level program finished → `task_terminate`.

### Helper coroutines ("libc")

Raw syscalls manipulate virtual addresses and byte counts — painful for
user code. So user programs `co_await` higher-level helpers from
`namespace u` (src/u.h): `u::w` (write string to fd 1), `u::read_line`,
`u::file_read`, `u::file_write`, `u::openf`, `u::scratch`, `u::strva`, ...
Each helper is itself a coroutine that `co_await`s the raw syscalls. The
kernel drives them exactly like programs: the helper runs on the *same
Task* (same PCB, same fd table, same page table), its frame is pushed on
`Task::helpers`, and when it `co_return`s the result is delivered to the
awaiting coroutine via `Task::helper_result`.

A `u::scratch(n)` call maps a user-memory scratch buffer (in the brk heap)
and caches it in the PCB; every helper that touches "user memory" copies
in/out through the MMU — the same way a real user process would.

## 3. Memory

### Physical memory

`PhysMem` (src/memory.h): 8192 frames × 4 KB = 32 MB, held in a
`std::vector<u8>` on the host heap. A 64-bit bitmap tracks free frames;
`refcnt[pfn]` counts the page-table entries sharing a frame (COW).

### Per-process address space

Every Task owns a two-level `PageTable` covering 4 GB
(top 10 bits → directory, next 10 → table, 12-bit offset). The user address
map is fixed (src/types.h):

```
0x00400000 - 0x007FFFFF   program text/rodata (read-only, shared via TextPool)
0x01000000 - 0x01FFFFFF   brk heap (16 MB max), grows up   (mmap)
0x03000000 - 0x03BFFFFF   data/scratch (2 MB window)
0x03C00000 - 0x03FFFFFF   reserved
0x04000000               stack top, grows down (2 MB window)
```

All user↔kernel buffer copies go through `Kernel::mmu_touch`, which walks
the page table (fault = E_ACCES), forces COW splits on write, and returns a
host pointer — the MMU is a function, not an exception handler, because
the "CPU" here never runs user code directly.

### Copy-on-write fork

`do_fork` deep-copies the page-table *structure* and shares every frame:
each shared PTE gets `PTE_COW` and `refcnt++`. The first write through
`mmu_touch` allocates a fresh frame, copies, and makes the PTE exclusive —
a genuine lazy COW scheme.

### Shared text pool

`/bin` "binaries" are MPB1 blobs (see §6). When a process execs one, its
text pages are mapped read-only from a ref-counted `TextPool`, so all
processes running the same program share the same physical text frames —
just like shared executable segments.

### Kernel heap

`KHeap`: 2 MB region, 8-byte headers (`u32 size, u32 free`), first-fit
allocation with backward coalescing on release. Everything the kernel side
allocates (File objects, socket buffers, copies of user strings) comes
from here.

## 4. Scheduling

- 16 priority levels (`NPRIORITY`), each a FIFO deque; `QUANTA = 8` kernel
  entries per slice (a "tick" advances when a task blocks or at 100 Hz).
- `TaskState`: NEW → READY → RUNNING → BLOCKED → ZOMBIE → DEAD.
- A task blocks with a `BlockReason` (console, pipe r/w, waitpid, socket,
  nanosleep, ping, accept, ...); the device/driver/event that unblocks it
  calls `wake_task`.
- `nice` adjusts priority (clamped); `yield` re-queues at the back of the
  same priority.
- The tick is injected by a host `std::thread` (interactive mode) or
  synthesized by the run loop (test mode: one tick per loop iteration in
  which a blocked task could not progress — fully deterministic).

## 5. Process management

- **fork** — `sc_fork` duplicates the PCB, clones the page table (COW),
  shares open file descriptions (refcnt++), and starts the child at
  `kernel_fork_entry`: dup2 the staged `exec_in/exec_out` onto fds 0/1,
  close every other inherited fd, then `execve`.
- **exec** — `sc_execve` looks the program up in the registry, maps its
  shared text, clears the address space (except the staged argv), and
  stages a *new* coroutine in `Task::exec_co`. The run loop swaps it in on
  the next kernel entry; the old frame and helper frames are destroyed.
  `exec` therefore keeps the pid (and parent/children) — exactly like
  Unix.
- **waitpid** — a parent blocking on `waitpid` is woken the moment a child
  terminates; the child's slot is marked `TASK_DEAD` and reaped by
  `Kernel::reap_zombies` on the next loop pass, so no task is ever freed
  while its frames are still live (this ordering is what a naive
  "reap immediately in the child's death path" gets wrong).
- **zombies/signals** — an un-waited exit leaves a ZOMBIE PCB with the
  exit code; `SIGCHLD` is delivered to the parent (default action: just a
  pending signal; the shell installs `-2` = ignore and relies on
  waitpid). `SIGKILL`/`SIGTERM` terminate unconditionally; user code can
  register a kernel handler for any signal (`signal()` syscall) — the
  shell registers a SIGINT handler that SIGKILLs its foreground jobs.
  A signal arriving while a task is in a blocking syscall aborts it with
  `-EINTR` instead of resuming it.

## 6. Filesystem

### VFS

`File` (src/fs.h) is a ref-counted open-file description with a vtable
(`read/write/lseek/close`). Every Task has a 32-entry fd table of
`File*`. The same `File` object can live in many tasks/fds (fork, dup2,
pipes, sockets-as-files), which is why offsets and flags live on the
description — including `O_APPEND`, which the write vop honors per call.
Read/write may return `FILE_BLOCK` (-1000); the kernel then blocks the
task (reason recorded on the task) and the driver's wake path re-queues it.

Backed by vtables: `UnixFs` files (FS_VOPS), character devices
(DEV_VOPS — `/dev/console`, `/dev/null`), pipes (PipeDev), sockets
(SOCK_VOPS — a socket *is* a File, so `read(2)` on a socket works).

### UnixFs on-disk format

8 MB image, 1 KB blocks, 128 inodes (64 B each), little-endian, magic
"MINF":

```
block 0            superblock
block 1            inode bitmap
block 2            block bitmap
blocks 3..(3+7)    inode table (16 inodes per block, 128 total)
the rest           data blocks
```

Inode: `mode, size, links, atime, mtime, type, data[6] (direct blocks),
indirect (one level → 256 more blocks), dev, pad`. Direct + one-level
indirection ⇒ files up to ~259 KB (the 8 MB volume is mostly for many
small files, which matches what the OS ships). Directory entries are
32 B: `u32 ino + char name[28]`. `resolve()` understands `/`, `.` and `..`;
missing final component returns "parent + last name" (used by open/mkdir/
unlink). `O_CREAT`/`O_TRUNC` are consumed at open time; `O_APPEND` is
stored on the File description.

Two instances: `rootfs` (disk-backed; the whole image sits in RAM and is
flushed on shutdown/`mkfs`) and `tmpfs` (RAM-backed; `/tmp`). `/dev`
inodes carry a `dev` id. `pick_fs()` (src/syscall.cpp) maps absolute
paths: `/tmp*` → tmpfs (re-rooted at `/`), everything else → rootfs;
relative paths go to whichever fs owns the cwd.

### "Binaries"

`MPB1 | u32 registry index | u32 rodata len | rodata` — a tagged blob that
`execve` verifies and maps. The program *itself* is the C++20 coroutine
function in the registry (`g_programs`, src/programs.cpp); the blob is the
"image" on disk, and the registry index is what the loader maps it to.

## 7. Networking

A `VirtualCable` connects two `Nic` objects with MAC + IP addresses:

```
  [ mini-os (192.168.1.1) ]== cable ==[ remote host (192.168.1.2) ]
```

The cable delivers full Ethernet frames (no MTU loss, no retransmission
pressure — but the stacks are written as if there were: seq/ack, SYN/SYN-
ACK/FIN handshakes, RST, checksums).

Our side (src/net.cpp): ARP table, IPv4 output/input, ICMP echo
(client), UDP, and a TCP client **and** server (socket, bind, listen,
accept, connect, send/recv — the socket *data path* is `do_send/do_recv`
shared with the SOCK_VOPS file vtable, so a socket fd behaves like any
other fd).

The remote host (src/net_remote.cpp) is a second, independent
implementation that simulates "the other machine": it answers ARP, ICMP
echo (with a 1–3 tick RTT so `ping` shows real round-trip times), a UDP
echo server on port 7, and a tiny HTTP/1.0 server on port 80 that serves
its own page. Nothing is hardwired between the two sides — both speak the
same wire formats over the cable.

Wire formats (all little-endian, on the wire): Ethernet 14 B; IPv4 20 B;
ICMP 8 B (checksum @12); UDP 8 B (checksum @6); TCP 16 B (checksum @14).

## 8. Shell and userland

`/bin/sh` (src/shell.cpp) runs as pid 1. It parses a line into pipeline
stages (`|`), per-stage redirections (`<`, `>`, `>>`) and a trailing `&`.
Builtins (`cd`, `pwd`, `echo`, `jobs`, `help`, `reboot`, `exit`) run in the
shell itself; everything else is forked: the shell opens the input/output
files, `forkprep`s the argv blob + staged fds, `fork`s, and the child's
`kernel_fork_entry` dup2s the staged fds onto 0/1 and `exec`s. Non-
background pipelines are waited on (reaped); `exit` SIGKILLs every live
child before terminating.

The 21 user programs in `g_programs`: sh, echo, cat, ls, ps, meminfo,
netstat, sleep, date, uname, mkdir, rmdir, rm, mv, ping, udpecho, httpd,
wget, stress, mallbench, fsbench. They are written against `namespace os`
(raw syscalls) and `namespace u` (the helper coroutines) — the same way
every other "user program" in this OS is written.

## 9. Console, input, output

`/dev/console` (ConsoleDev) is an input ring + output sink. The kernel
`kprint`s boot messages to it; the shell's prompt, the user programs'
output, and (in interactive mode) the typed keys all flow through it.
Output goes through the `Sink` (host stdout, or `MemSink` in tests — which
is also how tests capture console output). In test mode the whole script is
pre-loaded into the input ring and marked EOF, so a `read_line` that hits
the end is a clean EOF and the kernel powers off.

## 10. Errors and conventions

- Every filesystem/UnixFs call returns **0 on success, a negative errno on
  failure** (`-E_NOENT`, `-E_ISDIR`, ...). Syscall wrappers (`sc_*`) pass
  that through into `SResult{ i }` — so a user program sees `o.i < 0` as
  "failed, errno = -o.i". Getting this sign wrong is easy (it was, once: a
  `-(s64)r` double-negation turned `-E_NOENT` into a "valid fd 2" and
  `httpd` happily served fd 2's bytes); the `fs_shell_append_redirect` and
  `httpd_404_for_missing_path` tests guard both sides.
- `SResult{ i, p }`: `i` is a signed count/errno/fd/pid; `p` (rarely used)
  is a pointer into user memory for things like `read_line`.
- Blocking syscalls return the `SC_BLOCKED` sentinel; the kernel turns that
  into a block, and (if a signal interrupts the block) into `-EINTR`.

## 11. Testing

`tests/test.h` provides the `TEST`/`T_OK`/`T_EQ`/`T_HAS`/`T_LACKS`
framework and the `Booted` harness: construct a `Kernel` with
`hw_threads = false` (deterministic synthesized ticks), a `MemSink`, a
scripted input vector, and an optional disk path (`"ram"` or a real image
file — the persistence test uses a temp-dir image so it never depends on
the CWD). `boot_and_run(b)` boots and runs to power-off. Assertions are
against the captured console string and live kernel state (e.g.
`live_tasks() == 0`, so no process leaks past a test).

The suite is 42 tests: fs unit + booted, memory/MMU/COW, scheduler,
process (fork/exec/wait/zombie/kill), net (ping, UDP echo, HTTP loopback +
404), and shell integration (pipelines, redirection, background jobs,
stress, benchmarks).

## 12. What a "tick" means

One tick = 10 ms of OS time. In interactive mode a host thread injects a
tick every 10 ms of wall clock. In test mode the run loop synthesizes ticks
only when it is making no forward progress and some task is blocked on
time (nap/ping/socket-timeout) — which keeps tests fast *and*
deterministic, and is why a `sleep 100` in a test finishes in microseconds
of host time but reads as "1 s" on the OS clock.
