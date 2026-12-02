# Chapter 13 — wait & signals

A process that `fork`s a child has a *duty*: when the child dies, the
parent must *collect* its exit status. And a process that is *running* can
be *interrupted* — by a key (Ctrl+C), by its own logic, or by another
process. This chapter builds both halves of the "process lifecycle after
fork": **`waitpid`** (the parent's duty) and **signals** (the interrupt
mechanism). Together they make `kill`, Ctrl+C, and the shell's "wait for my
foreground job" all work.

## The zombie: what a dead process is

When a program's coroutine `co_return`s (or it is killed), the kernel does
not *delete* it immediately. It turns it into a **zombie**: the *address
space and coroutine frames are gone*, but the *PCB survives* — holding the
PID, the exit code, and the link to the parent. The zombie exists *only* so
the parent can `waitpid` and learn "my child pid N exited with code C."

The state machine (Chapter 2) walks it:

```
RUNNING --co_return/kill--> ZOMBIE --parent waitpid--> DEAD --reap_zombies--> (slot freed)
```

The `task_terminate` function (kernel.cpp) is the *entry* to ZOMBIE — it
runs when a task's coroutine completes or it is killed:

```cpp
void Kernel::task_terminate(Task* t, int code) {
    if (t->state == TASK_ZOMBIE || t->state == TASK_DEAD) return;
    clear_waiters(t);            // while state + block_key are still meaningful
    t->exited = true;
    t->exit_code = code;
    t->state = TASK_ZOMBIE;

    // close files
    for (int i = 0; i < MAXFD; i++) {
        if (t->fd[i]) {
            File* f = t->fd[i];
            t->fd[i] = nullptr;
            if (f->vops && f->vops->close) f->vops->close(f);
            if (--f->refcnt == 0) kheap.release((u8*)f);
        }
    }
    // release address space
    release_task_pages(t);
    t->pt.clear();
    t->heap_brk = HEAP_LO;

    // notify parent
    Task* p = task(t->ppid);
    if (p && p->live()) {
        if (p->state == TASK_BLOCKED && p->block_reason == BLK_WAITPID &&
            (p->block_key == t->pid || p->block_key == (u64)(-1))) {
            sc_waitpid_collect(p, (s64)t->pid);   // collect the child now
            p->pending = SResult{(s64)t->pid, (u8*)(uintptr_t)t->exit_code};
            wake_blocked(p);
        } else {
            p->pending_sig.push_back(SIGCHLD);
        }
    } else {
        t->ppid = 0;                        // orphan: kernel reaps
    }

    // the coroutine frames are no longer needed (exit code lives in the PCB)
    for (auto& h : t->helpers) h.destroy();
    t->helpers.clear();
    t->drive = TaskCo{};
    if (t->co) { t->co.destroy(); t->co = TaskCo{}; }
    if (t->exec_co) { t->exec_co.destroy(); t->exec_co = TaskCo{}; }
}
```

Walk it:

- **Idempotent guard.** If already ZOMBIE/DEAD, do nothing (a kill of a
  zombie is a no-op).
- **`clear_waiters(t)`** — *before* the state changes, tell every device
  (console, pipes, sockets, ping) that "the task that was waiting on you is
  gone; drop your `waiter == t` pointer." This must happen *while*
  `t->state` and `t->block_key` are still meaningful (a blocked task's
  `block_key` points at the device; once we change state, the device can no
  longer trust it). (Chapter 4's `clear_waiters`.)
- **ZOMBIE.** Set `exited`, `exit_code`, `state = TASK_ZOMBIE`. The PCB now
  *carries the exit status* — that is the whole reason the zombie exists.
- **Close files.** Each fd's `File` refcount decrements; released at zero.
  (The child's fds are *its* references; closing them may release the
  `File` if no one else holds it.)
- **Release address space.** `release_task_pages` (Chapter 10) + clear the
  page table. The child's memory is *gone* (its COW frames unshared, its
  text returned to the pool, its private frames freed).
- **Notify the parent.** Two cases:
  - The parent is *blocked in `waitpid`* for this child (or for *any*
    child, `block_key == -1`): **collect it now** — `sc_waitpid_collect`
    marks the child `TASK_DEAD` (status consumed) and the parent's
    `pending` becomes `{pid, exit_code}`; then `wake_blocked(parent)`. The
    parent's `waitpid` *resumes with the answer* (it does not re-scan).
  - The parent is *not* waiting (it's running, or waiting on something
    else): push `SIGCHLD` onto the parent's `pending_sig`. The parent will
    *see* the `SIGCHLD` at its next resume (and, if it ignores it — the
    shell does — it is simply noted; the zombie stays until the parent
    eventually `waitpid`s).
- **Orphan.** If the parent is *gone* (already reaped), the child's `ppid`
  becomes 0 and the kernel *reaps it* (via `reap_zombies`, below). This is
  the "orphans don't pile up" rule.
- **Destroy the frames.** The coroutine frames (top-level + helpers) are
  *no longer needed* — the exit code lives in the PCB, not the frame.
  Destroying them frees the host memory the frames used. (The task is now a
  *pure* PCB: a slot in the `tasks` array with a PID, exit code, and
  parent.)

`reap_zombies` (Chapter 4) is the *reclamation* — it runs every loop
iteration and frees slots that are `TASK_DEAD`:

```cpp
void Kernel::reap_zombies() {
    for (auto& tp : tasks) {
        Task* t = tp.get();
        if (!t) continue;
        if (t->state == TASK_ZOMBIE) {
            Task* p = task(t->ppid);
            if (!p) {                        // orphan or parent gone: kernel reaps
                t->state = TASK_DEAD;
                tp.reset();
            }
        } else if (t->state == TASK_DEAD) {
            tp.reset();                      // collected via waitpid: reclaim slot
        }
    }
}
```

A *zombie whose parent is gone* is reaped immediately (orphan rule). A
*zombie whose parent is alive* is left (the parent collects it via
`waitpid`). A *DEAD* task (status consumed) is freed — `tp.reset()` drops
the `unique_ptr`, the PID slot becomes reusable.

> **Design decision. `waitpid` *collects*; `reap_zombies` *reclaims*.**
> These are two separate steps, and the split is the safety. `waitpid` (the
> *parent's* syscall) *marks the child DEAD* and returns the status — but
> it does *not* free the child's PCB, because `task_terminate` (running on
> the *child's* behalf) is still executing and may still touch the child's
> fields. Freeing the PCB *under* `task_terminate` would be a use-after-free.
> So `waitpid` says "status consumed" (DEAD), and the *next* `reap_zombies`
> (running in the *loop*, not inside `task_terminate`) actually frees it.
> The two-step "mark, then reclaim-on-a-known-safe-boundary" is the same
> discipline as `clear_waiters` (mark the waiters stale *before* the state
> change) — **never free a structure that the code you're calling still
> touches.**

## `waitpid`: the parent's syscall

`sc_waitpid` (process.cpp) is the parent's "wait for a child to die":

```cpp
SResult Kernel::sc_waitpid(Task* t, s64 a0, s64, s64, s64) {
    s64 want = a0;
    for (auto& tp : tasks) {
        Task* c = tp.get();
        if (!c || c->state != TASK_ZOMBIE || c->ppid != t->pid) continue;
        if (want != -1 && (s64)c->pid != want) continue;
        s64 pid = c->pid;
        int code = c->exit_code;
        c->state = TASK_DEAD;
        tp.reset();                          // frees c: nothing may be read from it
        return SResult{pid, (u8*)(uintptr_t)code};
    }
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_WAITPID;
    t->block_key = (want == -1) ? (u64)(-1) : (u64)want;
    return SResult{SC_BLOCKED, nullptr};
}
```

Two paths:

- **A child is already a zombie** (it died before the parent called
  `waitpid`): find it (a zombie with `ppid == t->pid`, matching `want` or
  any if `want == -1`), *capture its PID and exit code*, mark it DEAD,
  **free the slot immediately** (`tp.reset()`), and return `{pid, code}`.
  (The capture-then-free is *critical*: `tp.reset()` destroys `c`, so you
  must read `c->pid` and `c->exit_code` *before* the reset, not after. The
  `s64 pid = c->pid; int code = c->exit_code;` lines exist *only* to make
  the subsequent `tp.reset()` safe.)
- **No child is a zombie yet:** block. `state = TASK_BLOCKED`,
  `block_reason = BLK_WAITPID`, `block_key = want` (or -1). Return
  `SC_BLOCKED`. The parent *sleeps* until a child dies, at which point
  `task_terminate` (above) calls `sc_waitpid_collect` + wakes it with
  `pending = {pid, code}`.

`sc_waitpid_collect` is the *other* `waitpid` — the one `task_terminate`
calls *on the parent's behalf* when the parent is already blocked:

```cpp
// sc_waitpid_collect: hand a zombie child to its waiting parent (used by
// task_terminate when the parent is blocked in waitpid). Returns the pid.
// The child's PCB is NOT freed here: task_terminate() is still executing on
// the child's behalf (its coroutine frames are destroyed after this call).
// Marking it DEAD is enough to record that its status has been consumed;
// reap_zombies() reclaims the slot on the next loop iteration, once the
// child is fully terminated.
s64 Kernel::sc_waitpid_collect(Task* parent, s64 want) {
    for (auto& tp : tasks) {
        Task* c = tp.get();
        if (!c || c->state != TASK_ZOMBIE || c->ppid != parent->pid) continue;
        if (want != -1 && (s64)c->pid != want) continue;
        c->state = TASK_DEAD;
        return c->pid;
    }
    return -1;
}
```

It *marks the child DEAD* (status consumed) but does *not* free it (the
two-step discipline, above). The parent's `waitpid` then *resumes* (woken by
`task_terminate`) with `pending = {pid, code}` — it does *not* re-scan; the
answer was handed to it.

> **Pitfall we hit — reading the zombie after `tp.reset()`.** The first
> `sc_waitpid` did `tp.reset(); return SResult{c->pid, (u8*)c->exit_code};`
> — it reset the slot *before* reading `c->pid` and `c->exit_code`. The
> `unique_ptr`'s destructor ran, `c` was *freed*, and the return read
> *freed* memory. It "worked" most of the time (the freed memory still held
> the old values), but under the test suite's allocator it *occasionally*
> returned a garbage PID or exit code — a flaky "waitpid returned the wrong
> status" bug that took a session to pin down. The fix: *capture* `pid` and
> `code` into locals *first*, then `tp.reset()`, then return the locals.
> **When you free a pointer, read everything you need from it *before* the
> free** — the "capture then release" pattern. (This is the same discipline
> as `clear_waiters` *before* the state change: order the "read the
> structure" before the "invalidate the structure.")

## Signals: sending

A **signal** is "an async event directed at a process." It is *sent* by
`kill` (a syscall) or by the *kernel itself* (Ctrl+C → `SIGINT`, a child
dies → `SIGCHLD`, a write to a broken pipe → `SIGPIPE`). Sending is
`do_kill` (kernel.cpp):

```cpp
int Kernel::do_kill(Task* victim, int sig) {
    if (!victim || sig < 1 || sig > NSIG) return -E_NOENT;
    if (victim->state == TASK_ZOMBIE) return 0;             // already dead
    if (sig != SIGKILL && victim->sig_action[sig] == -2) return 0;  // ignored
    victim->pending_sig.push_back(sig);
    if (victim->state == TASK_BLOCKED) {
        clear_waiters(victim);   // the syscall will return -EINTR; no device
                                  // may hold a waiter to this task any more
        wake_blocked(victim);
    }
    return 0;
}
```

- **Validate.** Bad victim or bad signal → `-E_NOENT`.
- **Already a zombie?** No-op (you can't signal a dead process).
- **Ignored?** If the victim has set `sig_action[sig] == -2` (ignore) and
  the signal is *not* `SIGKILL` (`SIGKILL` *cannot* be ignored — it is
  always fatal), no-op.
- **Record it.** Push `sig` onto `victim->pending_sig` — the signal is
  *pending*, not yet *delivered*. (Delivery is at the victim's next resume,
  below. This "pending until resume" is what makes signals *deterministic*:
  they take effect at a known boundary, never mid-statement — Chapter 4.)
- **Wake a blocked victim.** If the victim is *blocked* in a syscall, it
  must be *woken* so the signal can be delivered (and the blocked syscall
  returns `-EINTR`). `clear_waiters` first (the victim is about to stop
  being blocked; no device may hold a stale waiter to it), then
  `wake_blocked`.

`sc_kill` is the syscall wrapper (`kill(pid, sig)` → `do_kill`):

```cpp
SResult Kernel::sc_kill(Task*, s64 a0, s64 a1, s64, s64) {
    Task* v = task((u32)a0);
    if (!v) return SResult{-(s64)E_NOENT, nullptr};
    int r = do_kill(v, (int)a1);
    return SResult{(s64)r, nullptr};
}
```

## Signals: delivering

Delivery happens at the *top of a step*, in `deliver_signals` (kernel.cpp,
called from the run loop's step 4, Chapter 4):

```cpp
void Kernel::deliver_signals(Task* t) {
    if (t->pending_sig.empty()) return;
    for (int sig : t->pending_sig) {
        if (t->state != TASK_RUNNING) break;
        int act = (sig <= NSIG) ? t->sig_action[sig] : -1;
        if (act == -2) continue;                 // SIG_IGN
        if (sig == SIGCHLD && act == -1) continue;   // default: zombies only, no kill
        if (sig == SIGKILL || sig == SIGSEGV || act == -1) {
            char buf[96];
            snprintf(buf, sizeof buf,
                     "%s (pid %d) terminated by signal %d\n", t->comm, (int)t->pid, sig);
            kprint(buf);
            task_terminate(t, 128 + sig);
            return;
        }
        // user handler (kernel-registered callback)
        if (act >= 0 && act < (int)handlers.size()) {
            handlers[act](t);
        }
    }
    t->pending_sig.clear();
}
```

For each pending signal (in order):

- **Ignore** (`act == -2`): skip.
- **`SIGCHLD` with default** (`act == -1`): *skip* — a `SIGCHLD`'s "default
  action" is *not* "kill the parent" (that would be absurd); it is "a
  zombie exists; the parent should `waitpid`." So the default `SIGCHLD` is a
  *no-op* (the zombie is the record; the `SIGCHLD` just flags it). (The
  shell *ignores* `SIGCHLD` entirely — it reaps via `waitpid`, not via a
  handler.)
- **Fatal** (`SIGKILL`, `SIGSEGV`, or *any* signal with default action,
  `act == -1`): print "X (pid N) terminated by signal S" and
  `task_terminate(t, 128 + sig)` — the exit code is `128 + sig` (the Unix
  "killed by signal" convention: `SIGSEGV`=11 → 139, `SIGKILL`=9 → 137).
  *Return* (the task is dead; stop delivering the rest).
- **User handler** (`act >= 0`): call the *registered handler* —
  `handlers[act](t)`. The handler is a *kernel-registered callback* (a
  `void (*)(Task*)`), run *on the kernel's behalf*, at this resume boundary.
  (This is how the shell's `SIGINT` handler kills its foreground jobs —
  below.)

After the loop, `pending_sig.clear()` — all delivered.

> **Design decision. Signals are *delivered at a resume boundary*, not
> inline.** (This is the big one, and it is what makes the whole signal
> system *deterministic* and *testable*.) A signal is *recorded* in
> `pending_sig` when sent (`do_kill`), and *delivered* at the top of the
> victim's *next step* (`deliver_signals`). It is *never* delivered in the
> middle of a coroutine's execution — there is no "interrupt this C++
> statement." The consequence: a `SIGKILL` to a *running* task takes effect
> at its *next* `co_await`/step boundary (the task finishes its current
  kernel entry, then is killed). A `SIGKILL` to a *blocked* task wakes it
  (`do_kill`), and its pending syscall returns `-EINTR` (Chapter 4, step 4)
  *before* the kill is delivered. This "pending, then deliver-at-boundary"
  is the coroutine-model's answer to "signals are async": we make them
  *asynchronous with respect to the task* but *synchronous with respect to
  the kernel* — the kernel always knows *exactly* when a signal takes
  effect. (A real OS signal can arrive *mid-instruction*; here it arrives
  *mid-step*, at a known point. That is the honest limit, and it is what
  makes a test able to *assert* "after this `kill`, the task is a zombie.")

## The `signal` syscall: registering handlers

A program sets its *disposition* for a signal via `sc_signal` (syscall.cpp):

```cpp
SResult Kernel::sc_signal(Task* t, s64 a0, s64 a1, s64, s64) {
    int sig = (int)a0;
    if (sig < 1 || sig > NSIG) return SResult{-(s64)E_NOENT, nullptr};
    if (a1 == -1) {
        t->sig_action[sig] = -1;             // default (terminate)
    } else if (a1 == -2) {
        t->sig_action[sig] = -2;             // ignore
    } else {
        auto fn = (void (*)(Task*))a1;
        if (!fn) return SResult{-(s64)E_BADF, nullptr};
        handlers.push_back(fn);
        t->sig_action[sig] = (int)handlers.size() - 1;
    }
    return SResult{0, nullptr};
}
```

Three dispositions, encoded in `t->sig_action[sig]`:

- **`-1` = default.** (Terminate, for fatal signals; no-op, for `SIGCHLS`.)
- **`-2` = ignore.** (`SIG_IGN`.)
- **`>= 0` = handler.** A *kernel-registered callback*: the handler is a
  `void (*)(Task*)` function pointer, stored in the kernel's global
  `handlers` vector, and `sig_action[sig]` is its *index* into that vector.
  (The handler is a *function pointer*, not a coroutine — it runs
  *synchronously* in `deliver_signals`, on the kernel's behalf. It can
  touch the task's PCB (e.g. kill the task's foreground jobs) but it does
  *not* `co_await` — it is not a user coroutine, it is a *kernel callback*.)

The shell uses it at startup (`shell.cpp`):

```cpp
// SIGINT handler: kill the live foreground jobs (registered via the
// signal() syscall; the kernel invokes it on the shell's behalf).
static void shell_sigint(Task* t) {
    for (u32 pid : t->fg_jobs) {
        Task* v = t->k->task(pid);
        if (v) t->k->kill_task(v, SIGKILL);
    }
    t->fg_jobs.clear();
}
```

`shell_sigint` is the shell's `SIGINT` handler: it `SIGKILL`s every
foreground job and clears `fg_jobs`. The shell registers it via
`co_await os::signal(me, SIGINT, (s64)&shell_sigint)`. So when you press
Ctrl+C:

1. The keyboard driver injects `"\x03"` (Chapter 4).
2. `on_key` (Chapter 4) sees `\x03`, sends `SIGINT` to the console's reader
   (the shell, blocked in `read_line`) *and* to any task blocked in
   `waitpid` (a shell waiting on its foreground job).
3. The shell is woken. Its `read_line` returns `-EINTR` (the blocked read
   was interrupted, Chapter 4 step 4).
4. The shell's *next step* delivers the `SIGINT` (`deliver_signals`): the
   disposition is the `shell_sigint` handler, so `handlers[act](t)` runs
   `shell_sigint`, which `SIGKILL`s the foreground jobs.
5. The shell clears `fg_jobs`, prints a new prompt, and loops.

*That* is Ctrl+C. The `SIGINT` → "kill the foreground job" behavior is a
*handler the shell installed*, not a kernel builtin — the kernel just
*delivers* the signal; the *policy* (what `SIGINT` means) is the shell's.

## The other process syscalls

The remaining "process" syscalls are small and round out the lifecycle:

- **`sc_yield`** — "give up the CPU now." Sets `state = TASK_READY`,
  `slice = 0` (forces "back of the line," Chapter 4). A cooperative
  yield.
- **`sc_nice`** — "change my priority." Moves the task between ready
  queues (removing it from the old queue, adding to the new). (Clamped to
  `0..NPRIORITY-1`.)
- **`sc_nanosleep`** — "sleep for N ms." Blocks with `BLK_NAP`,
  `block_key = tick_ + ceil(N/10)`. The tick handler (Chapter 4) wakes it
  when the deadline arrives.
- **`sc_gettime`** — "what time is it?" Returns the *simulated* clock
  (`tick_ * 10` ms, and the tick count). (The OS has no host clock, Chapter
  1 — `date`/`uname` report the simulated one.)
- **`sc_getpid` / `sc_getppid`** — return `t->pid` / `t->ppid`.

> **Run it.** Signals are the *feel* of the OS. Boot, start a long job in
> the foreground (`stress 1000` — a busy loop), then press Ctrl+C. You
> should see `^C` (the kernel's echo), the `stress` job *die* (its `SIGKILL`
> → "stress (pid N) terminated by signal 9"), and the prompt return
> *immediately* (the shell's `waitpid` was interrupted by `SIGINT`, the
> handler killed `stress`, and the shell reaped it). Then run a background
> job (`stress 1000 &`), `jobs` (you'll see it listed), and Ctrl+C — the
> *background* job is *not* killed (Ctrl+C targets `fg_jobs`, and a `&`
> job is in `bg_jobs`). **Foreground and background jobs have different
> Ctrl+C semantics, and that difference is the `fg_jobs` vs `bg_jobs`
> split in the PCB (Chapter 3) + the shell's handler.**

> **Your move.**
> 1. Trace a `kill(pid, SIGKILL)` to a task that is *running* (not
>    blocked). Where exactly does the kill take effect? (The `SIGKILL` is
>    pushed to `pending_sig` (`do_kill`); the task finishes its current
>    kernel entry; at its *next* step, `deliver_signals` sees `SIGKILL`,
>    calls `task_terminate(t, 137)`, and the task is a zombie. The kill is
>    *deferred to the next step*, not immediate.)
> 2. Why does `do_kill` call `clear_waiters(victim)` *before* `wake_blocked`
>    when the victim is blocked? What goes wrong if the order is reversed?
>    (The victim is about to stop being blocked; its device's
>    `waiter == victim` pointer must be cleared *while* the victim's
>    `block_key` (pointing at the device) is still valid. If you `wake_blocked`
>    *first*, the victim's state changes to READY, and `clear_waiters`'s
>    "only trust `block_key` while blocked" check would skip clearing the
>    device's waiter — leaving a *stale* pointer to a now-ready (soon-to-be-
>    re-blocked-or-freed) task. A later device wake would touch a freed or
>    re-used task.)
> 3. A parent `fork`s two children (pids 5, 6) and calls `waitpid(-1)`
>    (wait for *any*). Child 5 dies first. Walk: `task_terminate` for 5
>    (parent blocked in `waitpid` with `block_key == -1`), `sc_waitpid_collect`,
>    the wake, and the parent's resume. Then child 6 dies — but the parent
>    has *already* resumed and is running (no longer blocked). What happens
>    to child 6's notification? (Child 6: parent is *not* blocked in
>    `waitpid` now, so `task_terminate` pushes `SIGCHLD` onto the parent's
>    `pending_sig`. The parent gets a `SIGCHLD` (default = no-op, since the
>    parent didn't set a handler) and child 6 stays a *zombie* until the
>    parent calls `waitpid` *again*. The parent must `waitpid` a *second*
>    time to collect child 6.)

Next: [Chapter 14 — The VFS](ch14-the-vfs.html).
