# Chapter 3 — The process control block

A process must be a *data structure*: something that lives in kernel memory,
survives every context switch, and tells the kernel everything the kernel
needs to know about a process in flight. In every real OS it has a name —
PCB (process control block), `task_struct`, `kproc` — and in this OS it is
a single struct in `src/task.h`:

```cpp
struct Task { /* the whole thing is below */ };
```

We build it by asking, one after another, *"what does the kernel need to
remember about this process?"* and adding a field for each answer. The
final struct is long; that is the point — it is the whole OS's opinion of a
process, in one place.

One warning before the tour, because you will want to try it: this struct
is a *map*, not a build step. Two of its member types do not exist yet —
`TaskCo` (Chapter 4) and `PageTable` (Chapter 8) — and a struct cannot
compile until the types of its embedded members do. (`File` appears only as
a pointer, so `task.h` gets by with a forward declaration, `struct File;`,
until Chapter 14.) So read the whole struct now and annotate the fields as
you meet them. `task.h` itself is written in Chapter 4 — the coroutine
machinery plus a staged `Task` that compiles on its own — and the
address-space members (`pt`, `heap_brk`) join it when `PageTable` lands in
Chapter 8.

## Identity and scheduling

```cpp
struct Task {
    // identity / scheduling
    u32 pid = 0, ppid = 0;
    TaskState state = TASK_NEW;
    int prio = 10;
    int slice = QUANTA;
    char comm[16] = "init";
    int exit_code = 0;
    bool exited = false;
    u64 ticks_used = 0;
```

- `pid` / `ppid` — the process ID and its parent's. PIDs are assigned by
  the kernel (Chapter 4) and are what `kill`, `waitpid`, `ps` speak of.
- `state` — a `TaskState`; Chapter 2 drew the machine, Chapter 4 writes
  the enum into `types.h`. The run loop reads it constantly;
  the device drivers *write* it (a blocked read sets `TASK_BLOCKED`).
- `prio` — one of 16 priority levels. The shell's children start at 10;
  `nice` moves a task between queues (Chapter 13's `sc_nice`).
- `slice` — the task's remaining quantum, in kernel entries (Chapter 4).
  `QUANTA = 8` at fork; decremented per kernel entry; exhausted ⇒ back of
  the queue.
- `comm` — 15 chars + NUL, the program name as `ps` prints it. Set at
  `exec` time.
- `exit_code` / `exited` — the status a zombie carries; `waitpid` returns
  it and then the slot dies.

> **Design decision. A fixed 16-byte `comm`.** Unix `TASK_COMM_LEN` is 16.
> We copy the convention because `ps` output is prettier with a short fixed
> column, and because "name the process" is one of those things every OS
> does in a struct field you never think about.

## The address space

```cpp
    // address space
    PageTable pt;
    u32 heap_brk = HEAP_LO;      // next free heap VA
    std::string prog_name;       // identity of the mapped text segment
    u32 text_pages = 0;
```

- `pt` — the process's *entire* page table, embedded in the PCB (Chapter 8
  builds the type). This is a deliberate contrast with real hardware,
  where the page tables live in physical memory and a register (`CR3` on
  x86) points at them. Here the table is a C++ object inside the PCB, which
  makes "what does this process own?" a single struct dump. The *shape* of
  the table (two levels, PTEs with `pfn` + flags) is exactly the x86
  shape, though.
- `heap_brk` — the `mmap` cursor (Chapter 8). Every `mmap` returns
  `heap_brk` and advances it; the heap is the only region a process can
  grow by itself.
- `prog_name` / `text_pages` — which program's text segment is mapped and
  how many pages of it. This is what lets `fork` refcount the shared text
  (Chapter 10) and `exec` unmap the old program's pages (Chapter 12).

## The file table

```cpp
    // files / cwd
    File* fd[MAXFD] = {0};
    u32 cwd = 1;                 // root inode (of rootfs, or of tmpfs if cwd_in_tmp)
    bool cwd_in_tmp = false;     // cwd refers to the tmpfs inode table
```

`fd` is the **32-slot file-descriptor table** — the heart of Chapter 14.
Each slot is a pointer to a `File` object (a refcounted *open file
description*), or `nullptr`. Slot 0 is stdin, 1 stdout, 2 stderr — not by
magic, but because the kernel wires them up that way at `init` (Chapter 6)
and every `exec` preserves them.

`cwd` is the process's current working directory, stored as an inode number
(1-based, `rootfs`'s table), plus a flag saying whether that number refers
to `rootfs` or the RAM `tmpfs` (Chapter 15). Relative paths (`open("f.txt")`)
are resolved against it; `chdir` moves it.

> **Design decision. `cwd` in the PCB, not in the filesystem.** Every
> process gets its own idea of "where am I" — that is what makes
> `cd` in one shell not `cd` another. Storing it as a plain inode number
> (plus which filesystem) keeps `chdir` to a two-field write and `getcwd`
> to a name walk (Chapter 15).

## The userland scratch buffer

```cpp
    // userland scratch buffer (staged via mmap, reused by the libc helpers)
    u32 scratch_va = 0, scratch_len = 0;
```

This is a bookkeeping field for the *user-side* "libc" (Chapter 22's `u.h`):
a cached per-task buffer in the process's own heap that helper functions
use to stage strings and buffers when they talk to the kernel. It exists so
that repeated `write`s reuse one `mmap`'d region instead of mapping a page
per call. It is *user* memory that the kernel tracks — the only field in
the PCB that exists to serve userland ergonomics rather than kernel
correctness.

## The shell's job tables

```cpp
    // shell: live job pids (fg: target of Ctrl+C / SIGINT; bg: 'cmd &' jobs)
    std::vector<u32> fg_jobs, bg_jobs;
```

Two exceptions to "the PCB is kernel business": the shell (which *is* a
process, pid 1) needs to remember which children are foreground (Ctrl+C
targets, Chapter 13) and which are background (`jobs` lists them, Chapter
16). We put the vectors in the PCB rather than a shell-private side table
because the kernel already knows how to clone/clear them at fork/exec, and
it keeps the shell's state inspectable from `ps`-style tooling.

## Signals

```cpp
    // signals
    std::vector<int> pending_sig;
    int sig_action[NSIG + 1];
```

- `pending_sig` — signals that have been *sent* but not yet *delivered*.
  The kernel delivers them at the next resume (Chapter 13); a signal sitting
  here while the task is blocked in a syscall turns that syscall into
  `-EINTR`.
- `sig_action[sig]` — the disposition, per signal:
  `-1` = default (usually: kill with `128+sig`), `-2` = ignore,
  `>= 0` = index into a kernel handler registry (Chapter 13). The shell
  sets `SIGCHLD` to `-2` (ignore) and `SIGINT` to a handler that kills its
  foreground job.

## Fork/exec staging

```cpp
    // fork/exec staging
    std::function<TaskCo(Task*)> child_entry;  // custom child coroutine (policy)
    bool exec_requested = false;
    std::string exec_path;
    std::vector<std::string> exec_argv;
    int exec_in = -1, exec_out = -1;   // child: dup2 these fds onto 0/1 before exec
```

This block is the machinery for the **fork+exec idiom** (Chapters 11–12).
The pattern: the *parent* stages what the *child* should do (which program
to `exec`, which file descriptors to wire onto stdin/stdout), then `fork`s.
The fields are:

- `child_entry` — an optional *custom child coroutine*. Default fork hands
  the child the "exec the staged program" entry; a program that wants its
  children to do something else (say, a worker loop) registers a factory
  here via `SET_CHILD` (that is how `stress` spawns its workers, Chapter 22).
- `exec_requested` / `exec_path` / `exec_argv` — "on fork, the child should
  `exec` this path with these args."
- `exec_in` / `exec_out` — which *already-open* fds the child should
  `dup2` onto 0 and 1 before it execs (the shell's redirect wiring).

> **Design decision. Stage *before* fork, not after.** The child's memory
> is copy-on-write shared with the parent (Chapter 10). If the child tried
> to *build* its argv or *decide* its exec path after forking, it would be
> writing into COW-shared pages — wasteful (each write forces a private
> copy) and, worse, a place to get aliasing wrong. So the parent (which
> owns the data) prepares everything *before* the fork; the fork *copies*
> the staging into the child and clears it from the parent (Chapter 11).
> The child's entry then just *consumes* it. This is exactly why
> `FORKPREP` exists as a syscall: the shell calls it to fill these fields,
> then calls `FORK`.

## The coroutine machinery

This is the part with no real-hardware analog, and the part that makes the
whole OS work. It is the smallest block but the most load-bearing:

```cpp
    // coroutine machinery
    TaskCo co;                 // the top-level program coroutine
    TaskCo exec_co;            // coroutine to install (execve)
    TaskCo drive;              // innermost suspended coroutine the kernel resumes
    bool sc_pending = false;   // a syscall is waiting for dispatch
    SResult helper_result{};   // result of the last completed helper
    std::vector<TaskCo> helpers; // live helper frames (destroyed on exec/exit)
    SResult pending{};         // value for the next resume
    u32 cur_syscall = 0;
    s64 sc_a[4] = {0, 0, 0, 0};
```

You do not need to fully understand these yet — Chapters 4–6 do — but
you need the *shape*:

- `co` — the process's **top-level program** coroutine (the `sh_entry`,
  `cat_main`, … that `exec` installed).
- `drive` — the **innermost suspended** coroutine the kernel will resume
  next. Usually `co` itself, but if the program is in the middle of a
  `u::` helper (a "libc" coroutine, Chapter 6), `drive` points at that
  helper.
- `helpers` — the stack of live helper frames. A process can be nested:
  program → `u::file_read` → `os::read` (suspended). `helpers` holds the
  frames between `drive` and `co`.
- `sc_pending` — "a syscall is on the table, the kernel must dispatch it."
  Set by the awaiter at `co_await` time; cleared after dispatch.
- `pending` — **the value the kernel will hand the process at its next
  resume.** This is the *return channel* of the syscall (Chapter 5). The
  kernel writes the syscall's result here just before it resumes the
  coroutine; the coroutine reads it back in `await_resume`.
- `cur_syscall` / `sc_a[4]` — the syscall number and its four arguments,
  recorded at `co_await` time so the kernel's dispatch (which happens *after*
  the coroutine has suspended) knows what to run.

> **Design decision. `pending` is a *promise*, not a variable the coroutine
> reads directly.** The coroutine cannot read `Task::pending` itself — it
> doesn't even know its own `Task*` reliably (helper coroutines are created
> mid-execution, before their owning task is fully registered). Instead the
> kernel writes `pending` into the *promise* (`d.promise().value`) right
> before `resume()`, and the coroutine's `await_resume()` reads
> `promise().value`. The PCB's `pending` is the kernel's staging copy; the
> promise is the coroutine's view. Keeping them separate is what lets the
> kernel reuse `pending` for the *next* syscall without clobbering the one
> being delivered. (This subtlety is why `TaskPromise::return_value` writes
> to `ret`, not `value` — `value` is reserved as the resume channel.
> Chapter 5 has the full awaiter code.)

## Blocking state

```cpp
    // blocking state
    int block_reason = BLK_NONE;
    u64 block_key = 0;           // pointer/id of the waited resource
    // a blocked read/recv/write keeps its parameters so the kernel can re-run
    // the vop on behalf of the task when the resource becomes available
    File* blk_file = nullptr;
    va_t blk_buf = 0;
    u32 blk_n = 0;
    bool blk_write = false;
```

When a task blocks on an I/O syscall, the kernel records *enough to restart
it later*: which file (`blk_file`), the user buffer address and length
(`blk_buf`, `blk_n`), and whether it was a read or a write (`blk_write`).
Then, when data actually arrives, the kernel's `wake_task` **re-runs the
vop on the task's behalf** and stores the real result in `pending`. This is
the "waking is more than re-queueing" idea (Chapter 6): a blocked read is
not just "put it back on the ready queue," it is "the read is now
completable, so go complete it."

## argv storage

```cpp
    // argv storage (kernel-side)
    std::vector<std::string> argv_store;
    std::vector<const char*> argv_ptr;
    int argc = 0;

    Kernel* k = nullptr;         // back-pointer (kernel callbacks need it)

    Task() { for (int i = 0; i < NSIG + 1; i++) sig_action[i] = -1; }
    const char* argv(int i) const { return i < argc ? argv_ptr[i] : nullptr; }
    bool live() const { return state != TASK_DEAD && state != TASK_ZOMBIE; }
};
```

`argv_store` holds the argument strings *by value* (so the `const char*`
pointers in `argv_ptr` never dangle), and `argc` counts them. The program's
entry point gets `argc`/`argv` from these (Chapter 12). `k` is the
back-pointer to the kernel, so kernel-registered signal handlers and device
callbacks can reach the scheduler from inside a task. And `live()` —
"am I still a live process?" — is the predicate the shutdown path and the
test harness both use to count "processes still alive at power-off."

> **Your move.**
> 1. Re-read the struct top to bottom. For each field, write the chapter
>    number where it earns its keep. (You should be able to, from this
>    chapter alone.)
> 2. `live()` returns false for ZOMBIE *and* DEAD. Why is a zombie "not
>    live"? (Hint: think about what the kernel still owes it — and what it
>    no longer needs to *schedule*.)
> 3. Find the one field in the struct that a *user program* can change
>    directly (via a syscall) versus one only the kernel touches. (`prio`
>    via `nice`; `pt` only the kernel.)

Next: [Chapter 4 — The run loop](ch04-the-run-loop.html).
