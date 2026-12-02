# Appendix A — The syscall table

Forty-seven syscalls. That is the *entire* ABI between userland and
kernel in this OS — every `co_await os::…` in the book resolves to a row
of the table below. If you are writing a new program (Chapter 22) or a
new test (Chapter 21), this is the reference to keep open.

## The conventions

Every syscall has the same shape: up to four `s64` arguments, one
`SResult` back. `call_syscall` (syscall.cpp) stages the arguments on the
PCB and `dispatch` runs the switch:

```cpp
SResult Kernel::call_syscall(Task* t, u32 num, s64 a0, s64 a1, s64 a2, s64 a3) {
    t->cur_syscall = num;
    t->sc_a[0] = a0; t->sc_a[1] = a1; t->sc_a[2] = a2; t->sc_a[3] = a3;
    return dispatch(t);
}
```

`SResult` is `{ s64 i, u8* p }`. Reading it:

- **`i >= 0` — success**, and `i` is the answer (an fd, a count, a pid…).
- **`i < 0` — failure**, and `i` is a *negative errno*. The numbers are
  the Linux values for the subset this OS needs (Chapter 2's decision):
  `E_OK=0, E_PERM=1, E_NOENT=2, E_INTR=4, E_IO=5, E_NOEXEC=8, E_BADF=9,
  E_NOMEM=12, E_ACCES=13, E_EXIST=17, E_NOTDIR=20, E_ISDIR=21, E_NOSPC=28,
  E_ROFS=30, E_PIPE=32, E_NOSYS=38, E_ADDRINUSE=98, E_TIMEDOUT=110,
  E_CONNREFUSED=111, E_NOTCONN=113`.
- **`i == SC_BLOCKED` (`-32000`, task.h)** — not an error: the kernel
  *suspended the task* and parked the arguments that were in flight
  (`blk_buf`, `blk_n`, `blk_file`). On wake the run loop re-runs the
  syscall from the top (Chapter 4). The `-32000` value is deliberately
  outside the errno range so no error can ever be mistaken for a block.
- **`p`** carries a *second* value: `waitpid` puts the exit code there
  (reinterpreted `u32`), `gettime` puts the raw tick count.

Three more rules the table assumes:

1. **Pointers are VAs.** Every "user" pointer in a0..a3 is a 32-bit
   virtual address, not a host pointer. Strings travel as
   `(va, length)` pairs and are copied out with `user_cstr`; bulk data
   crosses through `cp_to_user` / `cp_from_user`, which walk the MMU
   (`mmu_touch`, Chapter 8) and fail with `-E_ACCES` on a bad VA. One
   transfer is capped at 1 MB (`0x100000`).
2. **Signals interrupt blocks.** A signal arriving while you sit
   blocked turns the syscall's result into `-E_INTR` — the Chapter 16
   rule: *retry the call, never give up*.
3. **`u::` is the sugar, `os::` is the table.** The helper coroutines in
   `u.h` (`u::w`, `u::file_read`, `u::strva`, …) are userland *libc*
   built on these raw calls — they add the scratch buffer (Chapter 9),
   the copy-in/out and the "loop until the write is done" discipline.
   When you write a new program you may use either, exactly as a real
   user program may use `printf` or a raw `write`.

## The table

The numbers are the `Sysnum` values (types.h). "args" names `a0…a3`.

### File I/O — the fd table (Chapters 5, 14)

| # | name | args | returns |
| --- | --- | --- | --- |
| 1 | `READ` | `fd, va, n` | bytes read into `va` (`0` = EOF) / `-errno`. Blocks (`BLK_CONSOLE`, `BLK_PIPE_RD`, `BLK_SOCKET`) when the source is empty; data is copied *out* on wake. |
| 2 | `WRITE` | `fd, va, n` | bytes written / `-errno`. Blocks (`BLK_PIPE_WR`) when a pipe is full. May write fewer than `n` — hence `u::`'s loop. |
| 3 | `OPENF` | `path_va, path_len, flags` | an fd / `-errno`. Flags: `O_RDONLY=1, O_WRONLY=2, O_RDWR=3, O_CREAT=0x100, O_TRUNC=0x200, O_APPEND=0x400` (fs.h). Directories refuse `O_WRONLY` (`-E_ISDIR`). Open-time flags don't persist: the `File` keeps `flags & (O_RDWR\|O_APPEND)`. |
| 4 | `CLOSE` | `fd` | `0` / `-E_BADF`. Drops the slot, runs the vop `close`, decrements the description's refcount (Chapter 14). |
| 5 | `LSEEK` | `fd, off, whence` | new offset / `-errno` (`-E_IO` for fds with no seek). |
| 6 | `PIPE` | `va` | `0`. `va` (a user VA) receives `u32[2]` = `{read_fd, write_fd}`. |

### Memory (Chapters 7–10)

| # | name | args | returns |
| --- | --- | --- | --- |
| 15 | `MMAP` | `len` | a VA at `heap_brk` (rounded up, `heap_brk` advanced). Pages *materialize on first touch*; `-E_NOMEM` past `HEAP_MAX`. This is the OS's `brk`. |
| 16 | `MUNMAP` | `va, len` | `0`. Clears each PTE in the range; text pages go back to the `TextPool`, COW frames get unshared, private frames go to `PhysMem`. |

### Processes (Chapters 11–13)

| # | name | args | returns |
| --- | --- | --- | --- |
| 7 | `FORK` | — | the child's pid (to the *parent*). The child never sees this return: it starts a *new* coroutine — `kernel_fork_entry`, or a `child_entry` registered with `SET_CHILD` (the simulation's named fork shape, Chapter 23). |
| 8 | `EXECVE` | — | `0` on success — the run loop swaps in the new program's frame on the next step (Chapter 22). `-E_NOENT` (no such program or file), `-E_NOEXEC` (not a valid MPB1 / index mismatch), `-E_NOTDIR`, `-E_NOMEM`. Requires a staged exec (`FORKPREP`). |
| 9 | `WAITPID` | `want` | a child's pid in `i`, its exit code in `p`; `want` = a pid or `-1` (any). Reaps the zombie (state → `DEAD`, PCB freed). Blocks (`BLK_WAITPID`) when there is nothing yet. **`-E_INTR` must be retried** — the Chapter 16 bug lived in exactly this rule. |
| 10 | `EXIT` | `code` | `0` (`task_terminate`: fd close, parent `SIGCHLD`, state → `ZOMBIE`). |
| 11 | `GETPID` | — | the task's pid. |
| 12 | `GETPPID` | — | the parent's pid. |
| 13 | `KILL` | `pid, sig` | `0` / `-E_NOENT`. `do_kill` queues the signal; delivery is at the next run-loop boundary (Chapter 13). |
| 14 | `NICE` | `delta` | `0`. `prio + delta` clamped to `[0, NPRIORITY-1]` (16 levels); a READY task is moved between the ready rings. |
| 17 | `YIELD` | — | `0`. Gives up the slice and queues at the back of the ring. |
| 18 | `NANOSLEEP` | `ms` | blocks (`BLK_NAP`) until `tick + ceil(ms/10)`; the clock *is* `ticks × 10` ms (Chapter 4). |
| 19 | `GETTIME` | — | `i` = simulated uptime in ms (`tick × 10`), `p` = raw tick count. |

### Filesystem & directories (Chapters 14–15)

| # | name | args | returns |
| --- | --- | --- | --- |
| 20 | `MKDIR` | `path` | `0` / `-errno`. |
| 21 | `RMDIR` | `path` | `0` / `-errno` (non-empty → error). |
| 22 | `UNLINK` | `path` | `0` / `-errno`. |
| 23 | `RENAME` | `old, new` | `0` / `-errno`. Both paths must live in the *same* filesystem (rootfs or tmpfs) — cross-fs rename is `-E_BADF`. |
| 24 | `STAT` | `path, out_va` | `0`; a `StatInfo` block (ino, mode, size, links, atime, mtime, type) is copied to `out_va`. |
| 25 | `GETCWD` | `va, n` | bytes written. The path is truncated to fit `n`. |
| 26 | `CHDIR` | `path` | `0` / `-E_NOTDIR` (`-E_NOENT`). Sets `cwd` (1-based inode number) and which filesystem it points into. |
| 27 | `READDIR` | `fd, va, n` | number of `DirEnt`s (32 B each) copied; the cursor is the File's `off` in 32-byte steps, so repeated calls *page through* the directory. `-E_NOTDIR` for a non-directory fd. |

### Information (the "what is the machine" syscalls)

| # | name | args | returns |
| --- | --- | --- | --- |
| 28 | `UNAME` | `va, n` | `0`; a `UnameInfo` block (os, release, machine, uptime_ticks, page counts). |
| 39 | `NETINFO` | `va, n` | `0`; a `NetInfo` block (NIC + L4 + remote-host counters — what `netstat` prints). |
| 40 | `PS` | `va, n` | number of `PsInfo` rows written (`pid, ppid, prio, comm[16], state, ticks_used, pages`); state = `r/R/S/Z/?` — the `Z` row is what the zombie tests look for (Chapter 21). |
| 41 | `MEMINFO` | `va, n` | `0`; a `MemInfo` block (total/used/free pages, COW-shared frames, text-pool pages, kheap allocation count). |

### Networking (Chapters 17–20)

| # | name | args | returns |
| --- | --- | --- | --- |
| 29 | `SOCKET` | `type, port` | an fd / `-errno`. `SOCK_STREAM=1`, `SOCK_DGRAM=2`. A DGRAM socket may grab `port` at creation (`-E_ADDRINUSE` if taken); STREAM binds later. |
| 30 | `BIND` | `fd, port` | `0` / `-E_ADDRINUSE` (per *type* — a UDP and a TCP socket may share a port). |
| 31 | `LISTEN` | `fd` | `0` (STREAM only). Creates the listener `TcpConn` (state `1 LISTEN`); an ephemeral port if unbound. |
| 32 | `ACCEPT` | `fd` | the **fd** of the accepted connection (each accepted socket has its own fd, handed out by the kernel). Blocks (`BLK_ACCEPT`) until a connection completes. |
| 33 | `CONNECT` | `fd, ip, port` | `0` once established. DGRAM: just records the peer (immediate). STREAM: `127.x` is rewritten to our own IP (loopback, Chapter 17); SYN goes out, then blocks (`BLK_CONNECT`) — *re-entrant*: if you retry after `-E_INTR` while `SYN_SENT`, it blocks again on the in-flight handshake (the Chapter 19 fix). |
| 34 | `SEND` | `fd, va, n` | `n` / `-errno`. DGRAM: `-E_NOTCONN` without a peer; the first send grabs an ephemeral source port and builds a `UdpHdr` (len = `8+n`, checksum over the pseudo-header). STREAM: `-E_NOTCONN` unless the connection is `ESTAB` (state ≥ 4); otherwise `tcp_segment`. |
| 35 | `RECV` | `fd, va, n` | bytes / `0` (stream EOF — the peer FIN'd) / `-errno`. DGRAM consumes the *whole* pending datagram (datagram semantics); STREAM is a byte stream. Blocks (`BLK_SOCKET`) when empty; the fd is parked in `blk_file` so the wake re-runs *this* recv. |
| 36 | `PING` | `ip` | the RTT in ms if the reply arrived before the block (loopback); otherwise blocks (`BLK_PING`) and returns the RTT on wake. 200-tick timeout → `-E_TIMEDOUT` (Chapter 18). |
| 37 | `RESOLVE` | `name` | the IP as a `u32` / `-E_NOENT`. Literal dotted IPs pass through; otherwise `/etc/hosts` is consulted (line = `name ip`). |

### Signals (Chapter 13)

| # | name | args | returns |
| --- | --- | --- | --- |
| 38 | `SIGNAL` | `sig, action` | `0` / `-E_NOENT`. `action` = `-1` restore default, `-2` ignore, or a *host function pointer* `void (*)(Task*)` — the kernel keeps handlers in its own vector and the PCB stores an *index* (another one-way host→kernel pointer, named in Chapter 23). |

### The exec plumbing (the shell's job, Chapters 16, 22)

| # | name | args | returns |
| --- | --- | --- | --- |
| 42 | `FORKPREP` | `path, argv_va, a3` | `0`. `a3` packs: low 16 bits = argv blob length; bits 16–21 = `stdin_fd + 1`; bits 24–29 = `stdout_fd + 1` (0 = none). Stages `exec_requested/exec_path/exec_argv/exec_in/exec_out` on the *caller* — the next `FORK`'s child is the one that will `EXECVE`. |
| 43 | `SET_CHILD` | `fn` | `0`. `fn` is a host pointer `TaskCo (*)(Task*)`: a coroutine factory that the *child* runs instead of `kernel_fork_entry` (Chapter 11). Inherited by your own children (`stress` uses it to spawn its workers). |
| 44 | `DUP2` | `a, b` | `b`. Copies fd `a` onto `b`: the old `b` is closed (refcount rules), `a`'s description gains a reference. `a == b` is a no-op success. |

### The three simulation-only calls

These exist because "user" code here is a C++ coroutine *in the host
process* — so a program *can* hand the kernel a host pointer. The
discipline is that it **doesn't**: data still crosses the MMU, exactly
like a trap-based syscall would (Chapter 23's ledger, "checked, not
enforced").

| # | name | args | returns |
| --- | --- | --- | --- |
| 45 | `PUTSTR` | `host_ptr, len` | bytes written. Fast path for string *literals*: writes straight to the console device, no user-memory round trip. |
| 46 | `COPYIN` | `host_src, n, va` | `n` / `-E_ACCES`. host → user, through `cp_to_user`. |
| 47 | `COPYOUT` | `va, n, host_dst` | `n` / `-E_ACCES`. user → host, through `cp_from_user`. |

## Two things the table does *not* say

**The fd table is per-task** (`t->fd[MAXFD]`, 32 slots, `alloc_fd`
lowest-first), and the descriptions are refcounted `File` objects — so
two fds (yours and your child's, or both ends of a `dup2`) can point at
the *same* description, sharing its file position. That shared
`off` — not per-fd — is a design decision, not an accident: pipes and
sockets behave on it (Chapter 14).

**Blocking is the kernel's decision, not the vop's.** A vop signals
"no data, no space" by returning the sentinel `FILE_BLOCK` (`-1000`,
`File::FILE_BLOCK`); *the syscall layer* translates that into
`SC_BLOCKED` plus the parked arguments, and the vop parks a waiter
pointer (`rd_wait`/`wr_wait`). Later, when data *arrives* (a key typed,
a pipe reader drains space), the device calls `wake_task` on that
waiter, and the kernel's wake path re-runs the parked syscall (Chapters
6, 14). The discipline is one way only: **the task blocks; the machine
wakes it. Never the reverse.**

---

Next: [Appendix B — Wire formats](appendix-b-wire-formats.html).
