# Chapter 4 — The run loop

We have a `Kernel` object that prints a banner and powers off. Now we make it
*run things*. This chapter builds the three pillars of every OS:

1. **the ready queues** — where tasks wait their turn,
2. **the scheduler** — who runs next,
3. **the run loop** — the `while` loop that drives everything.

We also wire up **interrupts**: in a real OS, hardware signals the kernel
asynchronously. Here the "hardware" is the host (a timer thread, a keyboard
thread, and — in tests — the test harness itself), and it signals the kernel
the same way it always does: by queuing an interrupt into an inbox.

## Interrupts are just a queue

The kernel cannot be interrupted *while it is executing a line of C++*, in
the way a CPU can be. So we build the next best thing — and it is exactly
how OSes do it after the trap handler has started: an **interrupt queue**.
The host pushes events in; the kernel drains them in a known place, between
steps. In `kernel.h`:

```cpp
struct Irq { enum Type { TICK, KEY, HALT } type; std::string key; };

class Kernel {
    // ...
private:
    std::deque<Irq> irqs_;               // interrupt inbox
    std::mutex  irq_mu_;
    std::condition_variable irq_cv_;     // wake the run loop when something lands
    bool halted_ = false;
    u64 tick_ = 0;                       // the OS clock, in ticks
};
```

Three producers, all funneled through the same door:

```cpp
void Kernel::inject_tick() {
    {
        std::lock_guard<std::mutex> g(irq_mu_);
        if (halted_) return;
        irqs_.push_back({Irq::TICK, ""});
    }
    irq_cv_.notify_all();
}
```

- The **timer thread** (interactive mode) sleeps 10 ms and calls
  `inject_tick()` — that is our 100 Hz clock.
- The **keyboard thread** translates host keystrokes and calls
  `inject_key("x")`, `inject_key("\n")`, …
- `halt()` (our "power button") pushes a `HALT` event.

And here the `Options` struct grows for the first time. The skeleton
needed nothing; the run loop has to know *who drives the machine*:

```cpp
    struct Options {
        bool quiet = false;
        bool hw_threads = true;      // new: real timer + keyboard threads
    };
```

`hw_threads` answers that question in one bit: true in interactive mode
(a person, via the real host threads above), false in test mode (the
harness, deterministically). Every "interactive vs. test" branch in this
OS is on this one flag.

In **test mode** (`hw_threads = false`) there are no host threads at all; the
test harness calls `inject_tick()` and `inject_key()` from the test. That is
why the tests are bit-for-bit reproducible: *nothing runs on its own
schedule*.

The kernel drains the inbox once per loop iteration, before scheduling
anyone:

```cpp
void Kernel::service_irqs() {
    for (;;) {
        Irq e;
        {
            std::lock_guard<std::mutex> g(irq_mu_);
            if (irqs_.empty()) break;
            e = irqs_.front();
            irqs_.pop_front();
        }
        switch (e.type) {
            case Irq::TICK:  on_tick();  break;
            case Irq::KEY:   on_key(e.key); break;
            case Irq::HALT:  halted_ = true; break;
        }
        if (halted_) return;
    }
}
```

`on_tick()` is where the clock does its work — it also drives the virtual
cable (Chapter 17) and wakes timers:

```cpp
void Kernel::on_tick() {
    tick_++;
    cable.flush();                 // deliver queued ethernet frames (1 tick latency)
    net.on_tick();
    remote.on_tick();

    // wake sleepers
    for (auto& tp : tasks) {
        Task* t = tp.get();
        if (!t || t->state != TASK_BLOCKED) continue;
        if (t->block_reason == BLK_NAP && t->block_key <= tick_) {
            t->pending = SResult{0, nullptr};               // sleep finished
            wake_blocked(t);
        }
        if (t->block_reason == BLK_PING) {
            u64 age = tick_ - t->block_key;
            if (age > 200) {   // 2 s timeout
                t->pending = SResult{-(s64)E_TIMEDOUT, nullptr};
                wake_blocked(t);
            }
        }
    }
    if (opt.max_ticks && tick_ > opt.max_ticks) {
        kprint("!! watchdog: max ticks (%llu) exceeded, halting\n",
               (unsigned long long)opt.max_ticks);
        halted_ = true;
    }
}
```

Two things to notice. First, **sleeping is a blocked state with a
deadline**: a task that `nanosleep`s is stored in `TASK_BLOCKED` with
`block_reason = BLK_NAP` and `block_key = deadline_tick`. Every tick the
kernel scans for expired deadlines and wakes them — `wake_blocked` is just
"put it back on the ready queue" (below). Second, **the ping timeout lives
here**, not in the networking code: a `ping` that blocks for a reply parks
in `BLK_PING` with `block_key = tick at send`; after 200 ticks (2 s) the
kernel wakes it with `-E_TIMEDOUT`. The networking chapter (18) builds the
rest; this is the kernel's share.

The last lines of `on_tick` are new, and they bring the next option:

```cpp
    struct Options {
        bool quiet = false;
        bool hw_threads = true;
        u64 max_ticks = 0;           // new: watchdog, 0 = off
    };
```

`max_ticks` is a *watchdog*. The run loop runs until `halt()`, and a bug
— a deadlock, a task that never blocks and never finishes — would
otherwise spin the host forever. With a ceiling, the kernel powers itself
off with a note instead. `0` = off (interactive mode); the test suite
always sets one (Chapter 21) — it is the difference between a test that
*hangs* and one that *fails in three seconds and tells you where*.

`on_key` is where the keyboard becomes a *terminal*, not a device. Two
special bytes get meaning at the kernel level:

```cpp
void Kernel::on_key(const std::string& bytes) {
    for (char ch : bytes) {
        if (ch == '\x03') {                       // Ctrl+C -> SIGINT to fg
            if (console.rd_wait && console.rd_wait->live())
                kill_task(console.rd_wait, SIGINT);
            for (auto& tp : tasks) {
                Task* t = tp.get();
                if (t && t->state == TASK_BLOCKED && t->block_reason == BLK_WAITPID)
                    kill_task(t, SIGINT);
            }
            kprint("^C\n");
            continue;
        }
        if (ch == '\x04') {                       // Ctrl+D -> eof
            console.mark_eof();
            continue;
        }
        // tty echo
        if (ch == '\n') sink->write("\n", 1);
        else if (ch == '\b') sink->write("\b \b", 3);
        else if (ch >= 32) sink->write(&ch, 1);
    }
    console.key(bytes);
}
```

- **Ctrl+C** sends `SIGINT` to the console's current reader (that is the
  shell, blocked reading a command line) *and* to any task blocked in
  `waitpid` (a shell waiting on its foreground job). The shell's signal
  handler then kills its foreground jobs (Chapter 13). Note the kernel does
  **not** run the handler here — it only *delivers* the signal; the shell
  reacts at its next resume. That is what makes signals in this OS
  deterministic: a signal takes effect at a known point, never mid-statement.
- **Ctrl+D** sets EOF on the console, so `read_line` returns 0 and the shell
  can exit.
- **everything else is echoed by the kernel** — this is the TTY echo you see
  when typing. The characters then go into the console's input ring
  (Chapter 6), where the shell will read them.

> **Design decision. Interrupts are processed in one place, between
> steps.** On real hardware an interrupt can arrive *anytime*, and the
> trap handler must be careful about what it touches. Here the kernel
> chooses its own safe points: `service_irqs()` runs only between task
> steps, so an "interrupt handler" (`on_tick`) may do anything — wake
> tasks, drop frames, flush the filesystem — without locking a single
> kernel data structure. The price is that "interrupt" is no longer truly
> asynchronous *with respect to the kernel* (it is, with respect to the
> tasks). We pay for determinism with asynchrony; for an OS you can read
> and test, that is the right trade.

## Output: where does the console go?

A kernel prints. But "the screen" is a host concept, and the test suite
needs to *capture* what the kernel prints. The answer is the `sink`:

```cpp
struct ConsoleSink {
    virtual ~ConsoleSink() = default;
    virtual void write(const char* s, size_t n) = 0;
};
struct HostSink : ConsoleSink { void write(const char* s, size_t n) override; };
struct MemSink : ConsoleSink {
    std::string buf;
    void write(const char* s, size_t n) override { buf.append(s, n); }
};
```

Interactive mode uses a `HostSink` (writes to `stdout`); every test uses a
`MemSink`, and asserts on `sink.buf` after the boot. `kprint` is the kernel's
only printing function — everything the OS says goes through it — so the
seam rewires exactly one function. Chapter 1's `kprint` formatted its
argument and wrote straight to `stdout`; it now ends at `sink->write`:

```cpp
void Kernel::kprint(const char* fmt, ...) {
    char buf[512];
    std::va_list ap; va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    sink->write(buf, n);
}
```

(`HostSink::write` is literally what the old body did — `fwrite` +
`fflush` — so interactive mode is byte-for-byte unchanged; only the
*destination* is now an object.)

(No timestamps in the buffer: `[ 0.001]`-style prefixes are formatted by the
caller, like `kprint("[ 0.001] mounted root filesystem (%s)\n", img.c_str())`.
The number is `tick_/1000.0` formatted to three decimals — the "seconds
since boot" you see in the boot log.)

The struct grows with the seam:

```cpp
    struct Options {
        bool quiet = false;
        bool hw_threads = true;
        u64 max_ticks = 0;
        ConsoleSink* sink = nullptr;   // new: null -> host terminal
    };
```

A `nullptr` sink means "host terminal" (the kernel builds a `HostSink`
for itself); a test hands in a `MemSink` and asserts on `sink.buf`
afterwards — the "what it said" window of Chapter 21. The class gains
the members to match:

```cpp
private:
    std::unique_ptr<ConsoleSink> owned_sink;   // the kernel's own HostSink
    ConsoleSink* sink;                        // where every write goes
```

The constructor picks which one is live: `opt.sink` if a test passed one
in, otherwise it builds a `HostSink` into `owned_sink` (so it outlives
the pointer) — and `sink` is the one name the rest of the kernel uses.

## The ready queues

The kernel keeps tasks in an array of FIFO queues, one per priority level
(`NPRIORITY = 16`). A task at priority `p` waits in `ready[p]`; the
scheduler always serves the highest non-empty level first:

```cpp
    // kernel.h
    std::deque<Task*> ready[NPRIORITY];   // FIFO per priority level
```

Why FIFO inside a level? For a book that you can *trace by hand*, the
within-priority order has to be predictable: **first come, first served**.
A real OS uses round-robin time-slicing inside a priority, and that is what
this is — except our quantum is not milliseconds but *kernel entries*
(below).

## Choosing the next task

```cpp
Task* Kernel::next_task() {
    Task* cur = current_;
    if (cur && cur->state == TASK_READY && cur->slice > 0) {
        // keep it unless a higher-priority task just became runnable
        bool higher = false;
        for (int p = cur->prio + 1; p < NPRIORITY; p++)
            if (!ready[p].empty()) { higher = true; break; }
        if (!higher) return cur;
    }

    for (int p = NPRIORITY - 1; p >= 0; p--) {
        if (ready[p].empty()) continue;
        if (cur && cur->state == TASK_READY) {
            // cur has run out of quantum (or a higher-prio task appeared):
            // send it to the back of its line
            cur->slice = QUANTA;
            ready[cur->prio].push_back(cur);
        }
        Task* t = ready[p].front();
        ready[p].pop_front();
        t->slice = QUANTA;
        current_ = t;
        return t;
    }
    current_ = nullptr;
    return nullptr;
}
```

Read it as three rules:

1. **Priority preemption, at step granularity.** If a task at priority 15
   becomes runnable while a task at priority 5 is mid-step, the 5-task is
   not killed — it finishes its current step (one kernel entry), and the
   next `next_task()` picks the 15-task. Preemption happens *between*
   kernel entries.
2. **Keep the current task if it has slice left.** A task that ran a short
   syscall and came back to the ready state (e.g. after `yield`) is kept,
   provided no higher-priority task is waiting. This is what makes a
   process feel like it *continues* instead of bouncing around.
3. **Exhausted slice ⇒ back of the queue.** When the loop descends into the
   priority ladder and finds the current task still `READY` but out of
   slice, it is pushed to the *back* of its own queue with a fresh
   `QUANTA`. First-come, first-served, with a fair refill.

The quantum itself:

```cpp
Task* Kernel::alloc_task() {
    u32 pid = next_pid++;
    // a slot is reusable only if empty or holding a fully dead task;
    // zombies must keep their slot until the parent collects them
    while (pid < tasks.size() && tasks[pid] && tasks[pid]->state != TASK_DEAD) pid = next_pid++;
    while (pid >= tasks.size()) tasks.push_back(nullptr);
    auto t = std::make_unique<Task>();
    t->pid = pid;
    t->k = this;
    t->state = TASK_NEW;
    t->slice = QUANTA;
    tasks[pid] = std::move(t);
    pids_total++;
    return tasks[pid].get();
}
```

Tasks live in a `std::vector<std::unique_ptr<Task>> tasks` indexed by PID,
starting at 1 (PID 0 is reserved and unused — `ppid = 0` means "no parent").
PIDs are never reused until the slot is fully dead: the `while` loop skips
over live *and zombie* slots, which is what keeps `kill(pid)` from ever
hitting a process that merely looks free.

> **Design decision. Zombies hold their PID.** A finished process whose
> parent has not `waitpid`'d yet stays in `TASK_ZOMBIE` and keeps its slot.
> Real OSes do exactly this (the `task_struct` lingers with its status).
> It costs one vector slot and it makes two things true: (a) a `ps` of the
> moment shows the zombie, which is what debugging an uncollected child
> means in every real system; (b) `alloc_task` can never hand out a PID
> that a live `waitpid`-er is still reasoning about. Reclamation happens in
> `reap_zombies`, called every loop iteration:
>
> ```cpp
> void Kernel::reap_zombies() {
>     for (auto& tp : tasks) {
>         Task* t = tp.get();
>         if (!t) continue;
>         if (t->state == TASK_ZOMBIE) {
>             Task* p = task(t->ppid);
>             if (!p) {                        // orphan or parent gone: kernel reaps
>                 t->state = TASK_DEAD;
>                 tp.reset();
>             }
>         } else if (t->state == TASK_DEAD) {
>             tp.reset();                      // collected via waitpid: reclaim slot
>         }
>     }
> }
> ```
>
> A zombie whose parent is *alive* is left alone: the parent collects it
> through `waitpid` (Chapter 13), which sets `TASK_DEAD`, and the *next*
> `reap_zombies` frees the slot. A zombie whose parent is gone is reaped
> immediately — the orphan rule that prevents zombie pileups.

Waking is the other half of the queue machinery:

```cpp
void Kernel::wake_blocked(Task* t) {
    if (t->state != TASK_BLOCKED) return;
    t->block_reason = BLK_NONE;
    t->state = TASK_READY;
    t->slice = QUANTA;
    ready[t->prio].push_back(t);
}
```

Note `wake_blocked` is the *simple* wake — "you may run again." It is used
for timers (a `nanosleep` whose deadline arrived) and signals. There is a
*richer* wake for I/O, `wake_task` (Chapter 6), which re-runs the blocked
syscall on the task's behalf before putting it in the queue, because a
blocked read's "result" is not "you may run" — it is "here is the data."

## The run loop

Now the whole point. `Kernel::run()` is the machine's heartbeat. I will show
it in three passes. First, the skeleton:

```cpp
void Kernel::run() {
    running_ = true;
    while (running_ && !halted_) {
        service_irqs();          // (1) drain the interrupt inbox
        if (halted_) break;
        reap_zombies();          // (2) reclaim dead slots

        Task* t = next_task();   // (3) who runs next?
        if (!t) { /* idle: synthesize ticks / wait, see below */ }

        // ---- run one step of t ----
        // (4) deliver pending signals
        // (5) swap in an exec'd program, if any
        // (6) resume the suspended coroutine; dispatch any syscall
        // (7) park t (ready queue, or blocked, or dead)
    }
    running_ = false;
    shutdown_all();
}
```

Every OS is this loop. The interesting parts are the four things in the
body, so let's fill them in.

### Step (4): signals before anything else

```cpp
        bool had_sig = !t->pending_sig.empty();
        t->state = TASK_RUNNING;
        current_ = t;
        g_minos_task = t;           // coroutine code below runs as this task
        t->ticks_used++;

        deliver_signals(t);
        if (t->state != TASK_RUNNING) { current_ = nullptr; continue; }
        // a signal that arrived while we sat in a blocking syscall aborts it
        if (had_sig && t->pending.i == SC_BLOCKED)
            t->pending = SResult{-(s64)E_INTR, nullptr};
```

`deliver_signals` (Chapter 13) inspects `pending_sig`: for each signal, it
either ignores it, runs the user-registered handler *on the kernel's behalf*,
or kills the task (default action for a fatal signal). If the task dies
here, we `continue` — the loop picks the next task. Otherwise: if the task
was blocked in a syscall (`pending.i == SC_BLOCKED`) and a signal just
arrived, the syscall's pending result is *replaced* with `-EINTR`. That is
the Unix contract — "the read would have eventually returned, but a signal
interrupted it" — and it is how `Ctrl+C` unwinds a `cat /dev/console` that
is sitting in a blocking read.

### Step (5): install a freshly-exec'd program

```cpp
        if (t->exec_co) {
            // execve: swap in the new program's coroutine. The old frame
            // (suspended at the execve syscall, or never started for init)
            // and any live helper frames are discarded.
            for (auto& h : t->helpers) h.destroy();
            t->helpers.clear();
            if (t->co) t->co.destroy();
            t->co = t->exec_co;
            t->exec_co = TaskCo{};
            t->drive = t->co;
            t->sc_pending = false;
            t->state = TASK_READY;
            t->slice = QUANTA;
            current_ = t;               // holds its place; swap happened
            ctx_sw++;
            continue;
        }
```

`execve` is implemented as "the kernel swaps the task's top-level coroutine
out for a new one, same PID, same address space, same file table." (The old
program's text pages are unmapped by `execve` itself, Chapter 12.) This is
the one place a task's *identity* survives a complete replacement of its
*code* — and it is exactly what `exec` means: the process is the same
process, running a different program.

### Step (6): resume the coroutine, dispatch the syscall

This is the heart of the whole design, and Chapter 5 is devoted to it. The
shape here:

```cpp
        TaskCo d = (t->drive && !t->drive.done()) ? t->drive : t->co;
        for (;;) {
            d.promise().value = t->pending;   // deliver the result to the coroutine
            d.resume();

            if (!d.done()) {
                if (!t->sc_pending) {
                    // parked in a helper awaiter: the kernel starts the
                    // helper on the next step with a clean pending value
                    t->pending = SResult{0, nullptr};
                    break;
                }
                t->sc_pending = false;
                t->pending = dispatch(t);        // run the awaited syscall
                if (t->state != TASK_RUNNING) { d = TaskCo{}; break; }
                // blocked (SC_BLOCKED), re-ready (yield), or running on
                break;
            }

            if (d.promise().parent) {
                // a helper completed: destroy its frame and resume the
                // coroutine that co_awaited it
                TaskCo par = d.promise().parent;
                t->helper_result = d.promise().ret;
                for (auto it = t->helpers.begin(); it != t->helpers.end(); ++it)
                    if (*it == d) { t->helpers.erase(it); break; }
                d.destroy();
                d = par;
                t->drive = par;
                continue;
            }

            // the top-level program finished
            int code = (int)d.promise().ret.i;
            t->drive = TaskCo{};
            d = TaskCo{};
            task_terminate(t, code);            // destroys the coroutine frames
            break;
        }
```

Four outcomes of a `resume()`:

1. **The coroutine suspended with a syscall pending** (`sc_pending`): the
   kernel runs `dispatch(t)` — the big switch that runs the syscall and
   either returns a result, leaves the task running (e.g. `yield`), or
   blocks it. The result goes into `t->pending`, and on the *next* loop
   iteration it is written into `d.promise().value` and the coroutine is
   resumed, where `await_resume()` reads it.
2. **The coroutine suspended in a "libc" helper** (`sc_pending` false,
   helper not started): the kernel parks the program and marks the helper
   as `drive`; next step the kernel starts the helper. (Helpers are how
   `u::read_line` works — a userland function that itself issues syscalls.
   Chapter 6.)
3. **A helper completed** (`d.done()` and `d.promise().parent` is set): the
   kernel destroys the helper's frame, stashes its return value in
   `t->helper_result`, and resumes the *caller* (`par`), whose `co_await`
   expression evaluates to that value.
4. **The top-level program completed**: the kernel reads the exit code from
   the promise and calls `task_terminate` — which destroys all frames,
   unmaps the address space, closes the fds, and (if the parent is alive)
   leaves the task as a zombie with `SIGCHLD` to its parent (Chapter 13).

`dispatch` is a plain switch in `src/syscall.cpp` — the ABI made flesh:

```cpp
SResult Kernel::dispatch(Task* t) {
    s64 a0 = t->sc_a[0], a1 = t->sc_a[1], a2 = t->sc_a[2], a3 = t->sc_a[3];
    switch (t->cur_syscall) {
        case SYS_READ:      return sc_read(t, a0, a1, a2, a3);
        case SYS_WRITE:     return sc_write(t, a0, a1, a2, a3);
        case SYS_OPENF:     return sc_open(t, a0, a1, a2, a3);
        // ... 47 more cases, one per syscall ...
        default:            return SResult{-(s64)E_NOSYS, nullptr};
    }
}
```

Every `sc_*` function is one syscall's kernel side: validate, do the work,
return an `SResult`. We will read many of them in the chapters that
follow; the *shape* of them is established once and for all here.

### Step (7): park the task

After a step, the task is in one of three states: `TASK_BLOCKED` (a syscall
sent it to sleep), `TASK_RUNNING` (it finished a syscall and wants to keep
going), or `TASK_READY` (a syscall like `yield` put it back). The kernel
reconciles the first two with the ready queues, charging the quantum:

```cpp
        if (t->state == TASK_RUNNING || t->state == TASK_READY) {
            t->state = TASK_READY;
            if (t->slice > 0) {
                t->slice--;
                if (t->slice > 0) {
                    current_ = t;                   // keeps its quantum
                } else {
                    t->slice = QUANTA;
                    ready[t->prio].push_back(t);    // went to the back of the line
                    current_ = nullptr;
                }
            } else {
                t->slice = QUANTA;
                ready[t->prio].push_back(t);        // slice exhausted (yield)
                current_ = nullptr;
            }
        } else {
            current_ = nullptr;                 // blocked or terminated
        }
        g_minos_task = nullptr;
        ctx_sw++;
```

`ctx_sw` — the context-switch counter — increments on every transition, and
`ps` will show it later. The subtlety worth pausing on: **a task that
keeps its quantum does not go on any queue at all.** It stays in
`current_` with `state == TASK_READY`; `next_task()` finds it there and
hands it back. Only when the slice runs out (or a higher-priority task
appears) does it join the queue. That is why `QUANTA = 8` kernel entries is
a *slice*: it is the number of syscalls a task may make back-to-back before
the scheduler insists on looking at the other tasks.

## The idle case: what happens when nobody is runnable?

Look back at the skeleton: after `next_task()` returns `nullptr`, there is
code for "no task wants to run." It has two jobs, and they are *different*:

```cpp
        Task* t = next_task();
        if (!t) {
            bool any_live = false;
            for (auto& tp : tasks) if (tp && tp->live()) { any_live = true; break; }
            if (!any_live) break;                     // nothing at all: power off

            if (!opt.hw_threads) {
                // no hardware: synthesize a tick so time-dependent work
                // (retransmits, sleeps) can make progress
                bool busy = false;
                for (auto& tp : tasks)
                    if (tp && tp->state == TASK_BLOCKED) busy = true;
                if (busy) {
                    if (input_done_ || console.eof) {
                        bool timer_wake = false;
                        for (auto& tp : tasks)
                            if (tp && tp->state == TASK_BLOCKED &&
                                (tp->block_reason == BLK_NAP ||
                                 tp->block_reason == BLK_PING))
                                timer_wake = true;
                        if (timer_wake) quiet_ = 0;
                        else if (++quiet_ > 5000) break;
                    } else quiet_ = 0;
                    inject_tick();
                    continue;
                }
                if (input_done_ || console.eof) break;
                quiet_ = 0;
            }
            // wait for an interrupt
            std::unique_lock<std::mutex> g(irq_mu_);
            irq_cv_.wait_for(g, std::chrono::milliseconds(5));
            continue;
        }
```

- **Interactive mode** (`hw_threads = true`): the kernel has nothing to do
  and no ticks coming from tests, so it *waits on the condition variable*
  for up to 5 ms — the timer thread (10 ms period) will `notify_all` on the
  next tick. This is our "idle loop": the CPU is off, waiting for hardware.
- **Test mode** (`hw_threads = false`): if any task is *blocked*, the run
  loop **synthesizes a tick itself** (`inject_tick(); continue;`). Without
  this, a test that runs `sleep 100` and then checks the clock would hang
  forever: nothing is runnable, no host timer exists, and the clock would
  never advance. The synthesized tick is what makes "the OS makes progress
  on its own" true in a test.

  And because the test loop must also *terminate*, there is a **quiet
  counter**: once all input is consumed and no blocked task is bound to a
  timer wake (`BLK_NAP`, `BLK_PING`), 5000 consecutive idle iterations with
  no progress ⇒ the run loop breaks. The final "0 process(es) still alive"
  line is the test harness's way of saying *the OS powered itself off
  cleanly, with nothing leaked.*

> **Pitfall we hit.** The first version of the idle path broke
> unconditionally when `input_done_ && console.eof` — "no more input, so
> power off." It worked for `echo` tests and silently *killed the OS*
> mid-`ping`: the ping task was blocked in `BLK_PING` waiting for a reply
> that would arrive on a future tick, and the loop powered off before the
> tick came. The fix is the `timer_wake` scan: blocked tasks bound to a
> timer (`BLK_NAP`, `BLK_PING`) reset `quiet_`, so the clock keeps ticking
> until the timer actually fires. A blocked socket (`BLK_SOCKET`) does *not*
> reset the quiet counter — a socket with no pending data and no more input
  is a deadlock, and the test should time out, not hang.

## Booting init

Now we can actually *start* a process. At the end of `boot()`, after the
filesystem and network are up, the kernel creates PID 1 — the shell — and
hands it the console:

```cpp
    // ---- first process: the shell (pid 1) --------------------------------
    Task* init = alloc_task();
    init->pid = 1;
    init->ppid = 0;
    strcpy(init->comm, "sh");
    init->prio = 10;
    // stdin/stdout/stderr = /dev/console (two open file descriptions)
    File* c0 = open_dev(1, O_RDWR);
    File* c1 = open_dev(1, O_RDWR);
    init->fd[0] = c0;
    init->fd[1] = c1;
    init->fd[2] = c1;
    c1->refcnt = 2;
    init->exec_path = "/bin/sh";
    init->exec_argv = { "sh" };
    kprint("[ 0.004] starting init: /bin/sh (pid 1)");

    // install the shell coroutine via a synchronous execve
    init->exec_requested = true;
    if (do_execve(init) != 0) { kprint("execve /bin/sh failed\n"); return 1; }
    init->state = TASK_READY;
    ready[init->prio].push_back(init);
```

Note what this *is not*: it is not "run the shell." It is "make a PCB, give
it the console on 0/1/2, stage an exec of `/bin/sh`, and put it in the ready
queue." The `do_execve` here is a *synchronous* install — the kernel
creates the shell's coroutine now (from the program registry, Chapter 12)
and puts it in `init->co`. The shell's first `read_line` will block the
task in the run loop, and the *typing* that follows is where the machine
comes alive.

Before the last piece of `boot()`: a machine that can be *driven* needs
a way to say *who the user is* when no person is at the keyboard. Two
more fields join `Options`:

```cpp
    struct Options {
        bool quiet = false;
        bool hw_threads = true;
        u64 max_ticks = 0;
        ConsoleSink* sink = nullptr;
        std::vector<std::string> input;   // new: script lines (tests)
        std::string input_file;           // new: typed-in script (demo)
    };
```

- `input` — lines the kernel injects into the console's input ring
  (Chapter 6) *before the first tick*, then marks input done: the whole
  session, in hand. This is how a test drives the shell (Chapter 21).
- `input_file` — a file a host thread *types* line by line (120 ms
  apart), so a demo watches the OS work instead of a person typing: the
  `--script` flag, used by `scripts\demo.ps1`.

`boot()` then starts the host threads (timer, keyboard) if
`hw_threads` is set — unless there is scripted input, in which case no
keyboard thread is needed — and wires that input:

```cpp
    if (opt.hw_threads) {
        timer_thr_ = std::thread([this]() {
            while (running_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (halted_) break;
                inject_tick();
            }
        });
        if (opt.input_file.empty() && opt.input.empty()) {
            kb_thr_ = std::thread([this]() { this->interactive_keyboard(); });
        }
    }
```

The keyboard driver (`interactive_keyboard`, in `src/drivers.cpp`) polls
the host console every 20 ms with `_kbhit()`/`_getch()` and translates:
Enter → `inject_key("\n")`, Ctrl+C → `inject_key("\x03")", Ctrl+D →
`\x04`, printable characters as-is. The kernel never reads the host
terminal directly; it only ever sees `Irq::KEY` events. (On a non-Windows
host the interactive mode is unused — the tests inject keys — and the
driver falls back to a no-op.)

## Powering off

When the loop exits — `halted_` set, or nothing live left — the kernel does
one last thing: flush and report.

```cpp
void Kernel::shutdown_all() {
    if (opt.quiet) return;
    kprint("\n[ shutdown ] flushing filesystem, releasing tasks...\n");
    rootfs.flush();
    u32 alive = 0;
    for (auto& tp : tasks) if (tp && tp->live()) alive++;
    kprint("[ shutdown ] %u process(es) still alive at power-off, memory: %u MB used\n",
           alive, phys.used_bytes() / (1024 * 1024));
    kprint("bye.\n");
}
```

`rootfs.flush()` pushes any dirty filesystem blocks to the disk image
(Chapter 15). The `alive` count is the OS's own leak detector: a clean
power-off reads **`0 process(es) still alive`** — and every test asserts
exactly that. If a test ever prints `1 process(es) still alive`, a task
leaked, and the test fails.

> **Run it.** Boot the OS now and watch the loop from the outside:
>
> ```bat
> build\Release\mini-os.exe
> ```
> ```
>       .===============================.
>       |        M I N I - O S          |
>       |  C++20 kernel, 100 Hz tick    |
>       '==============================='
> [ 0.000] mini-os 1.0 (c++20/x64) booting...
> [ 0.000] physical memory: 8192 frames x 4096 B = 32 MB
> [ 0.001] mounted root filesystem (disk\disk.img)
> [ 0.002] tmpfs mounted at /tmp, devices registered in /dev
> [ 0.003] eth0 up: 192.168.1.1/24, remote host 192.168.1.2 on cable
> [ 0.004] starting init: /bin/sh (pid 1)
> [ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.
> mini-os:/$
> ```
>
> Type `ps` (the shell is already running; Chapter 16 explains how it is
> built — you do not need to understand it yet):
>
> ```
> mini-os:/$ ps
> PID  PPID  STATE   PRIO  SLICE  COMM
>    1     0  RUNNING   10     8  sh
> mini-os:/$
> ```
>
> That one line is the whole scheduler: PID 1, parent 0, priority 10, full
> quantum, running. Type `echo hi &` (a background job) and `ps` again —
> you will see the scheduler *in action*, the `echo` task in the ready
> queue for a step before it exits:
>
> ```
> mini-os:/$ ps
> PID  PPID  STATE   PRIO  SLICE  COMM
>    1     0  RUNNING   10     8  sh
> mini-os:/$
> ```
> (background jobs are reaped between your commands, which is why `ps` is
> usually quiet — that is `reap_zombies` doing its job.)

## What the loop buys us

Before we leave the loop, list what it gives you, because you will spend
the rest of the book using these properties:

- **The kernel is the only driver.** A task runs only when the loop
  `resume()`s it. There is no other path to user code. So: no task can
  run concurrently with the kernel, no two tasks run concurrently with each
  other (one host thread, one coroutine at a time), and *all* kernel data
  structures are effectively locked.
- **Time only moves when the loop moves.** `tick_` advances only in
  `on_tick`, which the loop calls. So a test that wants "1 second of OS
  time" injects 100 ticks. The OS has no wall clock.
- **Signals are delivered at resume boundaries, not mid-instruction.**
  `deliver_signals` runs at the top of a step. A `SIGKILL` to a blocked task
  wakes it, and its pending syscall returns `-EINTR` — never a torn state.
- **The quantum is in kernel entries.** A task that does 8 syscalls and
  comes back is rotated; a task that does one long `memcpy` in a single
  step (no `co_await`) runs to completion — it *cannot* be preempted mid-
  step. That is the one honesty limit of the coroutine model, and we live
  with it (Chapter 23).

> **Your move.**
> 1. Trace `next_task()` by hand for this queue state: `ready[15] = [A, B]`,
>    `ready[10] = [C]`, `current_ = C` with `slice = 1`. Who runs next?
>    (Answer: C finishes its step — `slice--` makes it 0 — then `next_task`
>    finds `ready[15]` non-empty, sends C to the back of `ready[10]`, and
>    returns A.)
> 2. Why does `wake_blocked` set `slice = QUANTA`? What would go wrong if a
>    woken task kept its *old* slice? (It could be woken after a long block
>    with `slice == 1`, run one step, and be rotated — while a task that
>    blocked *one step ago* gets a full quantum. Fairness is reset on wake.)
> 3. Add a `kprint` at the top of the `if (!t)` block that prints the
>    number of live and blocked tasks. Boot with `--script` feeding `sleep
>    100` then `exit`. Read the sequence: the OS goes idle, synthesizes
>    ticks, wakes the sleeper, runs it to completion, then powers off. Count
>    how many ticks it took.

Next: [Chapter 5 — The syscall trap](ch05-the-syscall-trap.html).
