# Chapter 11 — fork

`fork` is the syscall that makes an OS an OS: from one process, *two*. The
Unix contract is precise, and we will meet it exactly:

> **`fork`** duplicates the calling process. The child gets: a new PID, the
> parent's PID in its `ppid`, a *copy* of the parent's address space, a
> *shared* set of open file descriptions (same offsets, same refcounts), a
> copy of the signal dispositions, and — historically — the parent's
> program counter (the child "resumes" where the parent was). `fork`
> returns the child's PID to the parent and 0 to the child.

There is one twist in this OS, and it is the most important design decision
of the process chapters: **our "programs" are coroutines, and a coroutine
cannot be duplicated.** You cannot hand the child a *copy of the parent's
suspended frame* — the C++ runtime gives you one frame, and two coroutines
can't share it. So `fork` does not "resume the child where the parent was."
It gives the child a *fresh* coroutine, running a *policy* function: "apply
the staged redirections, `exec` the staged program, or exit." The child
*starts* there; it does not *continue* the parent.

That is not a cop-out — it is exactly what the **shell's** `fork`+`exec`
idiom is: the shell *never* wants the child to resume the shell's loop. It
wants the child to `exec` a program. (The one place a child *should* resume
the parent — a true `vfork`/clone-restart — is not needed by any program in
this OS, so we don't build it.)

## The idiom: stage, then fork

The shell launches a command in three acts, and `fork` is only the last:

1. **Stage.** The shell decides what the child should do: which program to
   `exec`, with which arguments, and which *already-open* file
   descriptions the child should wire onto stdin/stdout. It tells the
   kernel, *while still the parent*: `FORKPREP(path, argv, in_fd, out_fd)`.
2. **Fork.** `FORK` duplicates the process. The kernel *moves* the staging
   from the parent to the child (the parent's is cleared).
3. **Exec.** The child's policy coroutine (`kernel_fork_entry`, below)
   `dup2`s the staged fds onto 0/1, closes the rest, and `execve`s the
   staged program.

Why stage *before* the fork instead of letting the child *decide* after?
Two reasons, both about the COW memory of Chapter 10:

- The child's memory is *shared* with the parent until written. If the
  child *built* its argv or *chose* its exec path after forking, it would
  be *writing* into COW-shared pages — every write forcing a private copy,
  and (worse) a place to get aliasing wrong. The parent *owns* the data;
  the parent should prepare it.
- The staging lives in the *PCB* (kernel memory), not in the address
  space. So "moving the staging" is a *kernel* move (a few struct-field
  copies), independent of the COW page copying. The child's policy then just
  *reads* PCB fields — no user-memory writes at all before the `exec`.

> **Design decision. Stage *before* fork, not after.** (This is the same
> decision as Chapter 10's "the parent prepares the data.") The staging
> fields — `exec_requested`, `exec_path`, `exec_argv`, `exec_in`,
> `exec_out` (Chapter 3) — are *transient*: they exist to be *consumed* by
> the fork+exec. The kernel *moves* them (parent → child) at fork time and
> clears the parent's copy. If the kernel forgot to clear the parent's
> copy, the *parent* would also try to `exec` the staged program on its
> next `FORK`-ish event — a "the shell exec'd itself" bug. The move-and-
> clear is the whole "staging is one-shot" invariant.

## `FORKPREP`: the staging syscall

The shell calls `os::forkprep` (Chapter 5's wrapper), which is
`sc_forkprep` in `syscall.cpp`. It takes the path, an *argv blob*, and two
fds, and fills the PCB's staging fields:

```cpp
SResult Kernel::sc_forkprep(Task* t, s64 a0, s64 a1, s64 a2, s64 a3) {
    std::string path = user_cstr(this, t, (va_t)a0, (u32)a1);
    if (path.empty()) return SResult{-(s64)E_NOENT, nullptr};
    va_t argv_va = (va_t)a2;
    u32 argv_len = (u32)(a3 & 0xFFFF);
    int exec_in = (int)((a3 >> 16) & 0x3F) - 1;
    int exec_out = (int)((a3 >> 24) & 0x3F) - 1;
    if (argv_len == 0 || argv_len > 0x10000) return SResult{-(s64)E_BADF, nullptr};

    u8* tmp = kheap.alloc(argv_len + 4);
    if (!tmp) return SResult{-(s64)E_NOMEM, nullptr};
    if (!cp_from_user(this, t, argv_va, tmp, argv_len)) {
        kheap.release(tmp);
        return SResult{-(s64)E_ACCES, nullptr};
    }
    // layout: u32 argc, then argc NUL-terminated strings
    u32 argc = 0;
    memcpy(&argc, tmp, 4);
    std::vector<std::string> args;
    u32 off = 4;
    while (argc-- && off < argv_len) {
        const u8* p = tmp + off;
        u32 len = 0;
        while (off + len < argv_len && p[len]) len++;
        if (off + len >= argv_len) break;
        args.emplace_back((const char*)p, len);
        off += len + 1;
    }
    kheap.release(tmp);
    if (args.empty()) return SResult{-(s64)E_BADF, nullptr};

    t->exec_requested = true;
    t->exec_path = path;
    t->exec_argv = std::move(args);
    t->exec_in = exec_in;
    t->exec_out = exec_out;
    return SResult{0, nullptr};
}
```

The *argv blob* is a user-memory layout the shell builds: a `u32 argc`,
followed by `argc` NUL-terminated strings, packed contiguously. (The shell
builds it in its scratch buffer, Chapter 6, and passes the VA + length.)
`sc_forkprep` copies it in through the MMU (`cp_from_user`), parses the
strings into a kernel `std::vector<std::string>`, and stores them in
`t->exec_argv`. The `kheap.alloc` + `cp_from_user` + `kheap.release` dance
is the "all user data crosses the boundary through `cp_*`" invariant
(Chapter 8) in action.

The two fds (`exec_in`, `exec_out`) are *packed into the 4th syscall
argument* (`a3`), because `FORKPREP` has no more registers: the low 16 bits
hold the argv length, bits 16–21 hold `in_fd` (encoded as `fd + 1`, so
`-1` → 0 → decoded to `-1`), bits 24–29 hold `out_fd`. A syscall has four
`s64` arguments; when you need to pass *five* things (path, path-len,
argv-va, argv-len, in-fd, out-fd — that's six!), you *pack*. The encoding
is ugly, but it is *explicit* (the bit masks are right there), and it keeps
the syscall ABI at "four `s64`s" (Chapter 5). (The `os::forkprep` wrapper,
Chapter 5, does the packing for the caller:
`packed = argv_len | ((in+1) << 16) | ((out+1) << 24)`.)

## `do_fork`: the duplication

Now the fork itself. `sc_fork` is a one-liner (`return SResult{c->pid}`);
the work is in `do_fork` (`process.cpp`):

```cpp
Task* Kernel::do_fork(Task* parent) {
    Task* c = alloc_task();
    c->ppid = parent->pid;
    c->pt.clone_from(parent->pt);            // deep copy of the page tables

    // copy the address-space bookkeeping
    c->heap_brk = parent->heap_brk;
    c->prog_name = parent->prog_name;
    c->text_pages = parent->text_pages;
    c->scratch_va = parent->scratch_va;
    c->scratch_len = parent->scratch_len;
    c->fg_jobs.clear();                  // a child is never a shell

    // files: share the open file descriptions
    for (int i = 0; i < MAXFD; i++) {
        c->fd[i] = parent->fd[i];
        if (c->fd[i]) c->fd[i]->refcnt++;
    }
    c->cwd = parent->cwd;

    // signals / scheduling
    for (int i = 0; i < NSIG + 1; i++) c->sig_action[i] = parent->sig_action[i];
    c->prio = parent->prio;
    memcpy(c->comm, parent->comm, 16);
    c->slice = QUANTA;
    c->state = TASK_NEW;
    c->exited = false;
    c->exit_code = 0;
    c->ticks_used = 0;
    c->pending_sig.clear();
    c->block_reason = BLK_NONE;
    c->cur_syscall = 0;
    c->pending = SResult{0, nullptr};

    // fork/exec staging & child policy (moved to the child)
    c->child_entry = parent->child_entry;  // policy: inherited, not consumed
    c->exec_requested = parent->exec_requested;
    c->exec_path = parent->exec_path;
    c->exec_argv = parent->exec_argv;
    c->exec_in = parent->exec_in;
    c->exec_out = parent->exec_out;
    c->cwd_in_tmp = parent->cwd_in_tmp;
    parent->exec_requested = false;
    parent->exec_path.clear();
    parent->exec_argv.clear();
    parent->exec_in = -1;
    parent->exec_out = -1;

    // argv storage
    c->argv_store = parent->argv_store;
    c->argv_ptr = parent->argv_ptr;
    c->argc = parent->argc;

    // share the physical pages (copy-on-write)   [Chapter 10]
    for (int di = 0; di < PageTable::PD_ENTRIES; di++) {
        auto& tpt = c->pt.pd[di];
        if (!tpt) continue;
        for (int i = 0; i < PageTable::PT_ENTRIES; i++) {
            va_t va = (va_t)(di * PageTable::PT_ENTRIES + i) * PAGE;
            PTE& p = tpt->e[i];
            if (!p.present()) continue;
            if (va >= TEXT_LO && va < TEXT_MAX) {
                textpool.get(&phys, c->prog_name, (va - TEXT_LO) / PAGE, nullptr);
            } else {
                phys.share((int)p.pfn);
                p.flags |= PTE_COW;
                PTE& pp = parent->pt.pte(va);
                pp.flags |= PTE_COW;
            }
        }
    }

    // the child's coroutine
    c->co = c->child_entry ? c->child_entry(c) : kernel_fork_entry(c);
    c->co.promise().self = c;
    c->drive = c->co;              // the kernel resumes the child's entry

    c->state = TASK_READY;
    ready[c->prio].push_back(c);
    return c;
}
```

Walk the *categories* of what is copied, because "fork copies the process"
is a blur until you itemize it:

- **Identity.** New PID (`alloc_task`), `ppid = parent->pid`. (The parent's
  PID is *not* copied into the child as "my PID" — the child gets its own.)
- **Address space (the map).** `c->pt.clone_from(parent->pt)` — deep-copy
  the *page tables* (the PTEs), *not* the frames (Chapter 10: the frames are
  shared via COW). Plus the bookkeeping: `heap_brk`, `prog_name`,
  `text_pages`, `scratch_va/len` — all copied, so the child's `mmap` cursor
  and scratch buffer start where the parent's were.
- **Files (shared, not copied).** The loop copies the *pointers* (`c->fd[i]
  = parent->fd[i]`) and *increments each `File`'s refcount*. The child does
  *not* get new `File` objects — it shares the parent's *open file
  descriptions*, with the *same offsets*. That is the Unix guarantee: a
  `fork`'d child and parent writing to the *same* fd write to the *same*
  stream, at the *same* offset, and *see each other's* `lseek`. (The
  *separate* offset behavior — "each process has its own cursor" — is what
  you get from *two separate `open`s*, not from `fork`.)
- **Signals / scheduling.** Signal *dispositions* (`sig_action`) are copied
  (the child inherits the parent's handlers — though `kernel_fork_entry`
  resets them to default, below). Priority, `comm` copied. `slice`,
  `state`, `exited`, `exit_code`, `ticks_used`, `pending_sig`,
  `block_reason`, `cur_syscall`, `pending` all *reset* — the child starts
  fresh: ready, full quantum, no pending signals, no in-flight syscall.
- **Staging (moved).** The `exec_*` fields are copied to the child *and
  cleared in the parent* — the one-shot move (above). `child_entry` (the
  child *policy*) is *inherited, not consumed* (it can apply to *future*
  forks too).
- **argv.** Copied (the child's `argv_store`/`argv_ptr`/`argc` start as the
  parent's; the `exec` will replace them).
- **The frames (COW).** The big loop (Chapter 10): text pages bump the
  pool refcount; data pages `phys.share` + mark *both* PTEs COW.
- **The child's coroutine.** `c->co = c->child_entry ? c->child_entry(c) :
  kernel_fork_entry(c);` — the child's *entry* is a *fresh* coroutine,
  created now, running the policy. `c->drive = c->co` tells the run loop to
  resume *that*. And `c->state = TASK_READY; ready[c->prio].push_back(c);`
  — the child is *scheduled*.

> **Design decision. The child gets a *new* coroutine, not a copy of the
> parent's.** (This is the load-bearing decision of the whole process
> part.) A C++ coroutine frame is a *single* suspended function state; it
> cannot be cloned. So `fork` cannot give the child "the parent's program,
> paused at the `fork` call." Instead, the child runs a *policy* coroutine
> (`kernel_fork_entry` by default). For the shell's use case — "fork, then
> exec a program" — that is *exactly* right: the child's "program" *is* the
> program it `exec`s, and the policy is just the bridge. The cost is that a
> "true" `fork` (child resumes the parent's code) is not expressible; but
> no program in this OS needs it. (The `stress` program, Chapter 22, uses
> a *custom* child policy — a worker loop — which is the closest we get to
> "the child does something the parent didn't stage.")

## `kernel_fork_entry`: the default child policy

The child's entry, when no custom policy is registered, is
`kernel_fork_entry` (`task.cpp`):

```cpp
// Default policy coroutine for a freshly forked child:
//  - apply the staged fd redirections (dup2 in_fd->0, out_fd->1);
//  - exec the staged program (the classic shell fork+exec idiom);
//  - if nothing was staged, the child did nothing: exit with 127.
TaskCo kernel_fork_entry(Task* me) {
    // a fresh process starts with default signal disposition; handlers are
    // inherited by the child but the exec'd program sets up its own
    for (int i = 0; i < NSIG + 1; i++) me->sig_action[i] = -1;
    me->pending_sig.clear();

    if (me->exec_in >= 0) {
        SResult r = co_await os::dup2(me, me->exec_in, 0);
        if (r.i < 0) co_return SResult{126, nullptr};
    }
    if (me->exec_out >= 0) {
        SResult r = co_await os::dup2(me, me->exec_out, 1);
        if (r.i < 0) co_return SResult{126, nullptr};
    }
    // drop the extra fds the parent arranged (pipe ends, redirect files):
    // their descriptions are now referenced by 0/1
    for (int i = 3; i < MAXFD; i++)
        if (me->fd[i]) co_await os::close(me, i);

    if (me->exec_requested) {
        SResult r = co_await os::sys(me, SYS_EXECVE);
        // On success the kernel swaps this frame for the new program's frame,
        // so reaching co_return means exec failed.
        co_return SResult{r.i == 0 ? 0 : 127, nullptr};
    }
    co_return SResult{127, nullptr};
}
```

This is the *entire* shell-launch sequence, in the child:

1. **Reset signal dispositions** to default (`-1`). The child is a *fresh*
   process; it shouldn't inherit the shell's `SIGINT` handler (which kills
   the *shell's* foreground jobs — meaningless in the child). (The
   *dispositions* were copied in `do_fork`; this resets them. The `exec`
   will reset them again, but the child may run a few syscalls before the
   `exec`, so resetting *now* is correct.)
2. **`dup2(exec_in, 0)`** — if the shell staged an *input* fd (a redirect
   file, or a pipe read-end), make fd 0 point at it. `dup2` (below) closes
   the old fd 0 and copies the new one in.
3. **`dup2(exec_out, 1)`** — same for the output fd → fd 1.
4. **Close fds 3..MAXFD.** The shell opened extra fds (pipe ends, the
   redirect file) and handed the child *their numbers* (e.g. fd 5 is the
   pipe write-end). After `dup2`-ing the ones that matter onto 0/1, the
   child *closes the rest* — so the child doesn't leak the shell's pipe
   ends (a leaked pipe write-end is what keeps a pipe "open" and prevents
   the reader from seeing EOF — a classic shell bug, and the reason this
   loop exists).
5. **`execve`** — if staging says "exec this program," do it. On success the
   kernel *swaps this frame for the new program's frame* (Chapter 12), so
   *reaching* the `co_return` means the `exec` *failed* → exit 127 (the
   Unix "command not found" code).
6. **No staging?** Exit 127. (A `fork` with nothing staged is a no-op child;
   it dies quietly. This is the "the shell `fork`'d but didn't `forkprep`"
   path — a defensive exit, not an error.)

`dup2` is the syscall that makes redirection *possible* — it's the "make fd
B point at the same open description as fd A" primitive:

```cpp
SResult Kernel::sc_dup2(Task* t, s64 a0, s64 a1, s64, s64) {
    int a = (int)a0, b = (int)a1;
    if (a < 0 || a >= MAXFD || b < 0 || b >= MAXFD) return SResult{-(s64)E_BADF, nullptr};
    if (a == b) return SResult{b, nullptr};
    File* f = t->fd[a];
    if (!f) return SResult{-(s64)E_BADF, nullptr};
    if (t->fd[b]) {
        File* old = t->fd[b];
        t->fd[b] = nullptr;
        if (old->vops && old->vops->close) old->vops->close(old);
        if (--old->refcnt == 0) kheap.release((u8*)old);
    }
    t->fd[b] = f;
    f->refcnt++;
    return SResult{b, nullptr};
}
```

`dup2(a, b)`: if `b` is open, *close* it (decrement its `File` refcount,
release at zero); then point `fd[b]` at the *same* `File` as `fd[a]` (and
increment that `File`'s refcount). After `dup2(5, 1)`, fd 1 and fd 5 are
the *same* open description (same offset, same driver) — and the child's
later `close(5)` (step 4) drops *one* reference, leaving fd 1's reference
alive. That is the whole "redirection is a `dup2`" idea, and it is why a
redirect *shares* the file's offset with the original (the `File` is
shared).

## Custom child policies: `SET_CHILD`

Not every child is "exec a program." The `stress` program (Chapter 22)
wants its children to run a *worker loop*, not `exec`. It registers a
*custom* child policy via `SET_CHILD`:

```cpp
// A program registers its child policy by passing a coroutine factory:
//   static TaskCo server_child(Task* me) { ... }
//   co_await os::setchild(me, (s64)&server_child);
// Coroutine functions have an ordinary function signature, so a plain
// function pointer is enough for the ABI.
SResult Kernel::sc_setchild(Task* t, s64 a0, s64, s64, s64) {
    auto fn = (TaskCo (*)(Task*))a0;
    if (!fn) return SResult{-(s64)E_NOENT, nullptr};
    t->child_entry = fn;
    return SResult{0, nullptr};
}
```

A program `co_await os::setchild(me, (s64)&my_worker)` and stores a *function
pointer to a coroutine factory* in `t->child_entry`. Then, at `fork`,
`do_fork` does `c->co = c->child_entry ? c->child_entry(c) :
kernel_fork_entry(c)` — the child runs *your* coroutine, not the default
exec-bridge. (The factory takes the child's `Task*` and returns a
`TaskCo`.) This is how a program spawns *workers* — children that are not
"an exec'd program" but "a copy of a loop." It is the one place the
"child is a fresh coroutine" decision pays off: the child's coroutine is
*whatever the parent says it should be.*

> **Pitfall we hit — the leaked pipe write-end.** The first `kernel_fork_entry`
> did *not* have the `for (int i = 3; ...) close(i)` loop. A test ran
> `cat /tmp/file | wc` (a pipeline: the shell opens a pipe, gives the write-
> end to `cat` and the read-end to `wc`, as *extra* fds). `cat` finished and
> closed its fd, but the *shell's* copy of the pipe write-end was still open
> in the shell (and, without the close loop, in the *child* too). So `wc`'s
> `read` on the pipe *never* saw EOF — the pipe had a live write-end — and
> `wc` blocked forever. The test hung (the run loop's quiet counter eventually
> powered off, but `wc`'s output was missing). The fix: the child closes *all*
> the extra fds the shell arranged (3..MAXFD), after `dup2`-ing the ones that
> matter. **A pipeline is only as dead as its last open write-end** — and the
> child must not be the one holding a write-end open. (The *shell* also closes
> its own copies after forking all stages, `run_stages`, Chapter 16 — both
> sides must close, or the pipe lives forever.)

## The full trace: `echo hi`

Boot, type `echo hi`, Enter. Here is the *whole* fork+exec, end to end:

1. The shell (pid 1) is blocked in `read_line` (Chapter 6). You type
   `echo hi\n`. The console wakes the shell; `read_line` returns 7 (`echo
   hi`, NUL-terminated, newline stripped).
2. The shell parses the line (`parse_stages`, Chapter 16): one stage,
   tokens `["echo", "hi"]`, no redirects, not background.
3. `run_stages` (Chapter 16) builds the argv blob (`u32 argc=2`, `"echo\0"`,
   `"hi\0"`), copies it and the path (`/bin/echo`) into the shell's scratch
   buffer, and calls `os::forkprep(path_va, path_len, argv_va, argv_len,
   in=-1, out=-1)`. `sc_forkprep` fills the shell's PCB:
   `exec_requested = true`, `exec_path = "/bin/echo"`, `exec_argv =
   ["echo", "hi"]`, `exec_in = exec_out = -1`.
4. The shell calls `os::fork`. `do_fork` runs (above): allocates the child
   (pid 2), clones the page table, COW-shares the frames, shares the `File`s
   (refcount++ on the console `File`s), *moves* the staging to pid 2
   (clears the shell's), creates the child's coroutine =
   `kernel_fork_entry(c)`, and puts pid 2 on the ready queue. `sc_fork`
   returns pid 2 to the shell.
5. The shell records pid 2 in `fg_jobs` (foreground), then — because it's a
   foreground command — calls `os::waitpid(-1)` and *blocks* (`BLK_WAITPID`).
6. The run loop schedules pid 2 (the shell is blocked). pid 2 runs
   `kernel_fork_entry`: no `exec_in`/`exec_out` (both -1), so no `dup2`;
   closes fds 3.. (none open); `exec_requested` is true, so `co_await
   os::sys(me, SYS_EXECVE)`.
7. `sc_execve` → `do_execve` (Chapter 12): loads `/bin/echo` from the
   filesystem, verifies the MPB1 magic, tears down pid 2's *old* address
   space (the shell's COW pages — released via the pool/COW refcounts),
   maps `echo`'s text (from the `TextPool`), resets process state, and
   *installs* `echo_main`'s coroutine as `pid 2's `exec_co``. The run loop
   (Chapter 4, step 5) swaps the frame: pid 2 now runs `echo_main`.
8. `echo_main` (Chapter 22) builds the string `hi\n`, `co_await u::w(me,
   "hi\n")` → `write(1, ...)` → the console `File`'s `write` vop →
   `kprint` → the sink. You see `hi`.
9. `echo_main` `co_return`s 0. `task_terminate` (Chapter 13) closes pid 2's
   fds, releases its pages, marks it `TASK_ZOMBIE`, and (the shell is
   blocked in `waitpid`) calls `sc_waitpid_collect` + wakes the shell with
   `pending = {pid 2, exit_code 0}`.
10. The shell's `waitpid` returns pid 2. The shell increments `reaped`,
    sees `reaped == kids.size()`, clears `fg_jobs`, and loops back to the
    prompt.

*That* is `echo hi`. Every `fork`/`exec`/`wait` you will ever run in this
OS is this sequence. The shell (Chapter 16) is just "parse a line, build
the staging, `forkprep`, `fork`, `waitpid`." The kernel did all the work.

> **Your move.**
> 1. In `do_fork`, why is `c->pending_sig.clear()` and `c->pending =
>    SResult{0}` done, but `c->sig_action` is *copied* (not cleared)? What
>    would go wrong if `sig_action` were cleared? (The child *inherits*
>    dispositions — that is the Unix contract. Clearing them would mean a
>    child that catches `SIGINT` (e.g. a program that installs a handler
>    before `fork`) loses the handler in the child. `kernel_fork_entry`
>    *does* reset them for the *default* policy, but a *custom* policy might
>    want them. The copy is the safe default; the reset is the policy's
>    choice.)
> 2. `dup2(5, 1)` when fd 1 is already open (the console). Walk the refcounts
>    before and after. (Console `File` refcount: was 2 (fd 0 and fd 1 both
>    point at it, from boot) — actually, after boot, fd 1 and fd 2 share one
>    `File` (refcount 2), fd 0 is a separate `File` (refcount 1). `dup2(5,1)`:
>    close the old fd 1 (its `File` refcount 2 → 1, *not* released, because
>    fd 2 still points at it), then fd 1 = fd 5's `File`, refcount++.)
> 3. What is the *exit code* of a `fork`'d child that has *no* staging
>    (`exec_requested` false, no `child_entry`)? Trace `kernel_fork_entry` to
>    its end. (It `co_return`s 127. So `waitpid` would collect 127. That's
>    the "nothing to do" child — it dies as if the command wasn't found.)

Next: [Chapter 12 — exec](ch12-exec.html).
