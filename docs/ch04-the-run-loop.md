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

## What you will write in this chapter

- `src/types.h` **grows**: the process states, the block reasons, the
  scheduling constants, and the errnos.
- `src/task.h` **arrives** (new file): the coroutine machinery and the
  `Task` struct — as of *this* chapter (Chapter 3 was its map; the members
  it does not yet have are listed right after the file).
- `src/kernel.h` **grows**: the task table, the ready rings, the interrupt
  inbox, the host threads, and the loop's methods — all shown together,
  below.
- `src/kernel.cpp` **grows**: the interrupt handlers, the scheduler, the
  loop, and the new boot tail.
- `src/drivers.cpp` **arrives** (new file): the keyboard thread — the one
  piece of this chapter that is platform-split.

Where this chapter quotes a function in its *final* form (it references
things that arrive in later chapters), it is boxed and labeled **Map**:
read it, do not type it — the version you write is always the one before it.

## Interrupts are just a queue

The kernel cannot be interrupted *while it is executing a line of C++*, in
the way a CPU can be. So we build the next best thing — and it is exactly
how OSes do it after the trap handler has started: an **interrupt queue**.
The host pushes events in; the kernel drains them in a known place, between
steps. Here is everything `kernel.h` gains this chapter, in one place, so
you can see the shape of the file before we grow each part (the sink
members are explained in [Output](#output-where-does-the-console-go), the
task table in [The ready queues](#the-ready-queues)):

```cpp
// kernel.h grows (Chapter 4)
#include "task.h"
#include <array>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class Kernel {
public:
    // the boot options, as passed by main()
    Options opt;

    // the interrupt door: hardware (or a test) signals the kernel by
    // queueing an event; the run loop drains it in service_irqs()
    void inject_tick();
    void inject_key(const std::string& bytes);
    void halt();                 // request power-off (Chapter 1's one-liner
                                 // now pushes a HALT event)

private:
    // the output seam (the "Output" section)
    std::unique_ptr<ConsoleSink> owned_sink;   // the kernel's own HostSink
    ConsoleSink* sink;                        // where every write goes

    // task table
    std::vector<std::unique_ptr<Task>> tasks;
    std::array<std::deque<Task*>, NPRIORITY> ready;   // FIFO per priority level
    Task* current_ = nullptr;
    u32 next_pid = 1;
    u64 pids_total = 0;

    u64 tick_ = 0;                       // the OS clock, in ticks
    bool running_ = false;
    bool halted_ = false;               // (already here since Chapter 1)

    // irq machinery
    struct Irq { enum Type { TICK, KEY, HALT } type; std::string key; };
    std::deque<Irq> irqs_;               // interrupt inbox
    std::mutex  irq_mu_;
    std::condition_variable irq_cv_;     // wake the run loop when something lands
    std::thread timer_thr_;              // the 100 Hz clock (interactive)
    std::thread kb_thr_;                 // the keyboard (interactive)

    // the loop's machinery
    void service_irqs();
    void on_tick();
    void on_key(const std::string& bytes);
    Task* next_task();
    Task* alloc_task();
    void task_terminate(Task* t, int code);
    void wake_blocked(Task* t);
    void shutdown_all();
    void interactive_keyboard();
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

`inject_key` and the new `halt` are the same shape, one line apart:

```cpp
void Kernel::inject_key(const std::string& bytes) {
    {
        std::lock_guard<std::mutex> g(irq_mu_);
        if (halted_) return;
        irqs_.push_back({Irq::KEY, bytes});
    }
    irq_cv_.notify_all();
}

void Kernel::halt() {
    {
        std::lock_guard<std::mutex> g(irq_mu_);
        irqs_.push_back({Irq::HALT, ""});
    }
    irq_cv_.notify_all();
}
```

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

> **C++ note.** Three host-language pieces work in that block — and they
> are the only locks in the whole OS, because the *host* is multithreaded
> and the inbox is the one data structure shared between the host's
> threads and the main thread. (The kernel's own structures need none: as
> Chapter 1 established, the kernel is the only driver, and a host thread
> never touches the task table.) `std::mutex` + `std::lock_guard`: the
> guard locks the mutex when it is constructed and unlocks it on the way
> out of scope — even on an early `return` — so a lock can never leak. A
> `std::condition_variable` is a "wait until poked" object: `irq_cv_.
> wait_for(g, 5 ms)` atomically *releases* `irq_mu_` and sleeps the calling
> thread until `notify_all()` pokes it (or the 5 ms elapse). Why not just
> poll a flag in a loop? A race: you check the inbox, it is empty, you go
> to sleep — and an event lands *during* the sleep, so nothing ever wakes
> you. The condition variable closes exactly that gap: the check and the
> sleep happen as one atomic step under the mutex.

## The Task: task.h arrives

Before the clock or the queues can do anything, they need something to act
on: a `Task`. Chapter 3 drew the *whole* struct as a map; this is what
exists at the end of this chapter — and to get it, `types.h` grows first
(the states the run loop reads, the quantum it slices with, the errnos the
timer will return):

```cpp
// types.h grows (Chapter 4)

// process states (Chapter 2 drew the machine; this is its C++ form)
enum TaskState : int {
    TASK_NEW = 0, TASK_READY, TASK_RUNNING, TASK_BLOCKED, TASK_ZOMBIE, TASK_DEAD
};

// why a blocked task is asleep — the right waker uses this to find it
enum BlockReason : int {
    BLK_NONE = 0, BLK_NAP, BLK_PING
    // (grows: BLK_CONSOLE, BLK_PIPE_RD, BLK_PIPE_WR, BLK_WAITPID in
    //  Chapters 6 and 13; BLK_SOCKET, BLK_ACCEPT, BLK_CONNECT, BLK_ARP
    //  in Chapters 17–18)
};

// scheduling
constexpr int  QUANTA    = 8;    // scheduler slice (kernel entries per quantum)
constexpr int  NPRIORITY = 16;   // priority levels 0..15 (15 = highest)

// errnos — the real Unix values, kept in their real numbers so the code
// reads like the OSes you have used (the convention: Chapter 2's
// negative-errno returns)
enum Errno : int {
    E_OK = 0, E_PERM = 1, E_NOENT = 2, E_INTR = 4, E_IO = 5, E_NOEXEC = 8, E_BADF = 9,
    E_NOMEM = 12, E_ACCES = 13, E_EXIST = 17, E_NOTDIR = 20, E_ISDIR = 21,
    E_NOSPC = 28, E_ROFS = 30, E_PIPE = 32, E_NOSYS = 38, E_ADDRINUSE = 98,
    E_TIMEDOUT = 110, E_CONNREFUSED = 111, E_NOTCONN = 113
};
```

> **C++ note.** `enum TaskState : int` — the `: int` is the enum's
> *storage type*; without it the compiler picks (usually `int`, but not
> guaranteed, and `char` is a legal choice). We pin it to `int` so the
> state values are plain integers everywhere: the same width in the struct,
> in a `switch`, and in a debug print.

And the new file, `src/task.h` — the coroutine machinery first (the loop is
about to `resume()` coroutines, so the handle and the promise have to
exist), then the struct:

```cpp
// task.h - the Task (PCB) + the coroutine machinery
#pragma once
#include "types.h"
#include <coroutine>
#include <cstdlib>   // std::abort, for unhandled_exception

class Kernel;
struct Task;     // defined below; TaskPromise carries a back-pointer

struct SResult { s64 i; u8* p; };
// pending-value sentinel: a blocking syscall has no result yet. The kernel
// turns this into -EINTR when a signal interrupts the blocked task, or
// replaces it with the real result when the resource becomes available.
constexpr s64 SC_BLOCKED = -32000;

// The promise every OS coroutine uses. The kernel is the only driver: it
// stores the value it delivers in promise().value before every resume, so
// the coroutine's await_resume() sites read it.
struct TaskPromise;

struct TaskCo {
    using promise_type = TaskPromise;   // any function returning TaskCo is a
                                         // coroutine with this promise; the
                                         // handle is handed to the caller as
                                         // soon as initial_suspend suspends
    std::coroutine_handle<TaskPromise> h = {};
    TaskCo() = default;
    explicit TaskCo(std::coroutine_handle<TaskPromise> x) : h(x) {}
    TaskPromise& promise() const { return h.promise(); }
    void resume() { h.resume(); }
    bool done() const { return h.done(); }
    void destroy() { if (h) h.destroy(); }
    explicit operator bool() const { return static_cast<bool>(h); }
};

struct TaskPromise {
    Task* self = nullptr;      // the owning Task (set by the kernel)

    SResult value{};           // value delivered on resume (read by await_resume)
    SResult ret{};             // the co_return value (final result of this frame)

    TaskCo get_return_object() {
        return TaskCo{std::coroutine_handle<TaskPromise>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend()   noexcept { return {}; }
    // co_return writes to `ret`, NOT to `value`: the kernel reuses `value`
    // as the resume-delivery channel (it writes the next pending value into
    // it before every resume, which would clobber a result stored there).
    void return_value(SResult v) { ret = v; }
    void unhandled_exception() { std::abort(); }   // kernel panic (Chapter 5)
};

// the process control block, as of this chapter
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

    // blocking state
    int block_reason = BLK_NONE;
    u64 block_key = 0;           // deadline tick (BLK_NAP), send tick (BLK_PING)

    // coroutine machinery
    TaskCo co;                   // the top-level program coroutine
    SResult pending{};           // value for the next resume

    Kernel* k = nullptr;         // back-pointer (kernel callbacks need it)

    bool live() const { return state != TASK_DEAD && state != TASK_ZOMBIE; }
};
```

> **C++ note.** The coroutine machinery, line by line. When the compiler
> sees `TaskCo init_program(Task*) { ... co_return ...; }`, it rewrites that
> function into two things: a *promise object* (a `TaskPromise`, the block
> you just wrote) and a *frame* — a heap allocation holding the promise, the
> function's local variables, and exactly where execution paused. The call
> itself does **not** start the function: it builds the frame, runs the
> code up to the first suspension point, and hands you a **handle**
> (`coroutine_handle<TaskPromise>`) — a ticket that says "this frame;
> resume it here." `TaskCo` is our wrapper around that ticket, and the
> `using promise_type = TaskPromise;` line is how the compiler knows which
> promise to build for every function that returns a `TaskCo`. The
> promise's special members are hooks the compiler calls at fixed moments:
>
> - `get_return_object()` — at frame creation; returns what the coroutine
>   call returns (here: the `TaskCo` handle itself).
> - `initial_suspend()` — "pause right after the frame is built?"
>   `suspend_always` says yes: a program is *built, not started*, and the
>   kernel's first `resume()` is what runs its first line.
> - `final_suspend()` — "what happens at `co_return`?" `suspend_always`
>   says the frame *parks* there: the handle reports `done() == true`, but
>   the frame — locals and the `ret` value included — is still alive. That
>   is why the run loop can read `d.promise().ret` after the resume, and
>   why the frame is freed only by `task_terminate`'s `destroy()`.
> - `return_value(v)` — where the `co_return` expression lands (in `ret`).
> - `unhandled_exception()` — the crash hook: an exception escaping the
>   frame aborts the host, which for an OS is the right answer.
>
> On the handle itself: `resume()` continues from the last suspension
> point; `done()` means "reached final_suspend"; `if (t->co)` works because
> of the `explicit operator bool()` (converts to a bool only in a
> conditional, never implicitly elsewhere); and `noexcept` on the suspend
> functions is a contract with the compiler — "these cannot throw" — which
> it uses to generate cheaper code.

Two things to notice. `initial_suspend` is `suspend_always`: a program's
coroutine is *built, not started* — the kernel's first `resume()` is what
runs its first line. That is what makes the kernel the only driver. And
`Task` is not the struct from Chapter 3: it grows the way `Options` grows,
a member at a time —

- `sc_pending`, `cur_syscall`, `drive` — the syscall trap (Chapter 5);
- `helpers`, `helper_result`, and `TaskCo`'s awaiter — the userland "libc"
  helpers (Chapter 6);
- `pt`, `heap_brk`, `prog_name`, `text_pages` — the address space
  (Chapter 8);
- `pending_sig`, `sig_action[]`, `fg_jobs`/`bg_jobs` — signals and jobs
  (Chapter 13);
- `fd[]`, `cwd` — the file table (Chapter 14);
- `exec_requested`, `exec_path`, `exec_argv`, … — the fork/exec staging
  (Chapters 11–12).

The includes this chapter earns: `kernel.h` gets the ones in the growth
block above (`task.h` plus the containers it now uses); `kernel.cpp` adds
`<chrono>` (the timer thread's sleep, the inbox's `wait_for`); `task.h`
adds `<cstdlib>` (for `std::abort` in `unhandled_exception`); and
`drivers.cpp` is a new file that includes what its platform branch needs.

## The clock: on_tick

`on_tick()` is where the clock does its work — it also drives the virtual
cable (Chapter 17) and wakes timers; as of this chapter the cable is not
there yet, so the function is just the clock and its wakeups:

```cpp
void Kernel::on_tick() {
    tick_++;
    // (Chapter 17 adds the cable/network lines here)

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

## Keystrokes: on_key, for now

`on_key` is where the keyboard becomes a *terminal*, not a device. But the
terminal's other half — the input ring that a program reads from, and the
Ctrl+C/Ctrl+D handling — belongs to the console, which arrives in Chapter
6. As of this chapter, `on_key` does the one thing that is purely the
kernel's: **TTY echo** — the bytes back out through the sink before they
go anywhere:

```cpp
void Kernel::on_key(const std::string& bytes) {
    // tty echo — the kernel's share of the terminal
    for (char ch : bytes) {
        if (ch == '\n') sink->write("\n", 1);
        else if (ch == '\b') sink->write("\b \b", 3);
        else if (ch >= 32) sink->write(&ch, 1);
    }
}
```

> **Map: `on_key` in final form.** Read, do not type — it reaches into
> `console` (Chapter 6) and calls `kill_task` (Chapter 13), neither of
> which exists yet. Chapter 6 replaces the function with this one,
> growing it in place:
>
> ```cpp
> void Kernel::on_key(const std::string& bytes) {
>     for (char ch : bytes) {
>         if (ch == '\x03') {                       // Ctrl+C -> SIGINT to fg
>             if (console.rd_wait && console.rd_wait->live())
>                 kill_task(console.rd_wait, SIGINT);
>             for (auto& tp : tasks) {
>                 Task* t = tp.get();
>                 if (t && t->state == TASK_BLOCKED && t->block_reason == BLK_WAITPID)
>                     kill_task(t, SIGINT);
>             }
>             kprint("^C\n");
>             continue;
>         }
>         if (ch == '\x04') {                       // Ctrl+D -> eof
>             console.mark_eof();
>             continue;
>         }
>         // tty echo
>         if (ch == '\n') sink->write("\n", 1);
>         else if (ch == '\b') sink->write("\b \b", 3);
>         else if (ch >= 32) sink->write(&ch, 1);
>     }
>     console.key(bytes);
> }
> ```

What the final version does with the special bytes:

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
needs to *capture* what the kernel prints. The answer is the `sink` (the
structs live in `kernel.h`, above the class — they are the `owned_sink` /
`sink` members in the growth block above):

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

> **C++ note.** The sink trio is the first *polymorphism* in the book.
> `virtual void write(const char* s, size_t n) = 0;` makes `write` a
> *pure virtual*: any call through a `ConsoleSink*` (the declared type of
> the kernel's `sink` member) dispatches at run time to the *derived*
> class's `write`, based on the object actually pointed at — that dispatch
> is the **vtable**, a hidden table of function pointers the compiler
> builds for each class with virtuals. The `= 0` also means "you cannot
> construct a `ConsoleSink`": it is a contract (the interface a sink must
> honor), not a thing. And `override` on `HostSink::write` and
> `MemSink::write` is a compiler check that you really are overriding —
> without it, a typo in the signature would silently declare a brand-new
> function.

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

```cpp
void HostSink::write(const char* s, size_t n) {
    std::fwrite(s, 1, n, stdout);
    std::fflush(stdout);
}
```

(This is literally what the old body did — `fwrite` + `fflush` — so
interactive mode is byte-for-byte unchanged; only the *destination* is now
an object.)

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
afterwards — the "what it said" window of Chapter 21. The constructor
(Chapter 1's) picks which one is live:

```cpp
Kernel::Kernel(Options o)
    : opt(std::move(o)), owned_sink(nullptr), sink(nullptr) {
    if (opt.sink) sink = opt.sink;
    else { owned_sink = std::make_unique<HostSink>(); sink = owned_sink.get(); }
}
```

(`opt.sink` if a test passed one in, otherwise a fresh `HostSink` into
`owned_sink`, so it outlives the pointer — and `sink` is the one name the
rest of the kernel uses. The later chapters append more members to this
constructor — the filesystems in Chapter 7, the console in Chapter 6 —
the choice itself never changes.)

## The ready queues

The kernel keeps tasks in an array of FIFO queues, one per priority level
(`NPRIORITY = 16`). A task at priority `p` waits in `ready[p]`; the
scheduler always serves the highest non-empty level first:

```cpp
    // (kernel.h — in the growth block above)
    std::array<std::deque<Task*>, NPRIORITY> ready;   // FIFO per priority level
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

Allocating a task:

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

> **C++ note.** `std::unique_ptr<Task>` — "exactly one owner; it owns
> exclusively." When the `unique_ptr` dies (goes out of scope, is
> `reset()`, or the vector shrinks), it `delete`s its `Task`. That is the
> entire memory model of the task table: the kernel owns every task, and a
> task's death is just "someone stopped pointing at it." And
> `std::make_unique<Task>()` is the safe factory: the old spelling
> `std::unique_ptr<Task>(new Task())` can be mis-parsed as a function
> declaration, and would leak the allocation if an exception fired between
> the `new` and the assignment. `make_unique` cannot do either wrong.

> **Design decision. Zombies hold their PID.** A finished process whose
> parent has not `waitpid`'d yet stays in `TASK_ZOMBIE` and keeps its slot.
> Real OSes do exactly this (the `task_struct` lingers with its status).
> It costs one vector slot and it makes two things true: (a) a `ps` of the
> moment shows the zombie, which is what debugging an uncollected child
> means in every real system; (b) `alloc_task` can never hand out a PID
> that a live `waitpid`-er is still reasoning about. Reclamation happens in
> `reap_zombies`, called every loop iteration — **map**, it arrives in
> Chapter 13 with `waitpid` (the run-loop line that calls it is marked in
> the skeleton below):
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
> immediately — the orphan rule that prevents zombie pileups. (The
> `task(pid)` accessor it uses is a one-liner that lands with it.)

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

Now the whole point. `Kernel::run()` is the machine's heartbeat. Here it is
in full, as of this chapter — with the three things later chapters will
add to it (signals, the exec swap, the syscall dispatch) marked in place:

```cpp
void Kernel::run() {
    running_ = true;
    while (running_ && !halted_) {
        service_irqs();          // (1) drain the interrupt inbox
        if (halted_) break;
        // (2) [Chapter 13] reap_zombies() — reclaim dead slots

        Task* t = next_task();   // (3) who runs next?
        if (!t) {
            bool any_live = false;
            for (auto& tp : tasks) if (tp && tp->live()) { any_live = true; break; }
            if (!any_live) break;            // everyone is dead: power off
            // [Chapter 6] the input-drain (quiet_) logic lands here
            // wait a few ms for an interrupt (a tick, a keystroke, a halt)
            std::unique_lock<std::mutex> g(irq_mu_);
            irq_cv_.wait_for(g, std::chrono::milliseconds(5));
            continue;
        }

        // ---- run one step of t ----
        t->state = TASK_RUNNING;
        current_ = t;
        t->ticks_used++;
        // (4) [Chapter 13] deliver pending signals — "before anything else"
        // (5) [Chapter 12] swap in an exec'd program, if any

        // (6) resume the suspended coroutine
        TaskCo d = t->co;
        d.promise().value = t->pending;   // deliver the result to the coroutine
        d.resume();
        if (d.done()) {
            // the top-level program finished
            task_terminate(t, (int)d.promise().ret.i);
        }
        // (if !d.done(): it suspended with a syscall pending — Chapter 5
        //  adds the dispatch of it, right here. At this point no program
        //  can suspend: they have no syscalls to await.)

        // (7) park t — the scheduler's bookkeeping: a task that is still
        //     alive goes back to its ready queue (with its slice accounted
        //     for); a blocked or terminated task goes nowhere.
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
    }
    running_ = false;
    halted_ = true;           // tell the host threads to stop (the keyboard
                              // thread loops on !halted_)
    shutdown_all();
}
```

Every OS is this loop: *drain the interrupts, pick a task, run it one
step, park it.* The steps that get filled in by later chapters are the
interesting ones, so let's look at each — as the loop stands at the **end
of the book** (all three are maps):

> **Map: the full step, final form.** This is steps (4)–(6) as they read
> once Chapters 5, 12, and 13 have landed — signals first, the exec swap,
> and the resume/dispatch loop with its helper handling:
>
> ```cpp
>         bool had_sig = !t->pending_sig.empty();
>         t->state = TASK_RUNNING;
>         current_ = t;
>         g_minos_task = t;           // coroutine code below runs as this task
>         t->ticks_used++;
>
>         deliver_signals(t);
>         if (t->state != TASK_RUNNING) { current_ = nullptr; continue; }
>         // a signal that arrived while we sat in a blocking syscall aborts it
>         if (had_sig && t->pending.i == SC_BLOCKED)
>             t->pending = SResult{-(s64)E_INTR, nullptr};
>
>         if (t->exec_co) {
>             // execve: swap in the new program's coroutine. The old frame
>             // (suspended at the execve syscall, or never started for init)
>             // and any live helper frames are discarded.
>             for (auto& h : t->helpers) h.destroy();
>             t->helpers.clear();
>             if (t->co) t->co.destroy();
>             t->co = t->exec_co;
>             t->exec_co = TaskCo{};
>             t->drive = t->co;
>             t->sc_pending = false;
>             t->state = TASK_READY;
>             t->slice = QUANTA;
>             current_ = t;               // holds its place; swap happened
>             ctx_sw++;
>             continue;
>         }
>
>         TaskCo d = (t->drive && !t->drive.done()) ? t->drive : t->co;
>         for (;;) {
>             d.promise().value = t->pending;   // deliver the result to the coroutine
>             d.resume();
>
>             if (!d.done()) {
>                 if (!t->sc_pending) {
>                     // parked in a helper awaiter: the kernel starts the
>                     // helper on the next step with a clean pending value
>                     t->pending = SResult{0, nullptr};
>                     break;
>                 }
>                 t->sc_pending = false;
>                 t->pending = dispatch(t);        // run the awaited syscall
>                 if (t->state != TASK_RUNNING) { d = TaskCo{}; break; }
>                 // blocked (SC_BLOCKED), re-ready (yield), or running on
>                 break;
>             }
>
>             if (d.promise().parent) {
>                 // a helper completed: destroy its frame and resume the
>                 // coroutine that co_awaited it
>                 TaskCo par = d.promise().parent;
>                 t->helper_result = d.promise().ret;
>                 for (auto it = t->helpers.begin(); it != t->helpers.end(); ++it)
>                     if (*it == d) { t->helpers.erase(it); break; }
>                 d.destroy();
>                 d = par;
>                 t->drive = par;
>                 continue;
>             }
>
>             // the top-level program finished
>             int code = (int)d.promise().ret.i;
>             t->drive = TaskCo{};
>             d = TaskCo{};
>             task_terminate(t, code);            // destroys the coroutine frames
>             break;
>         }
> ```

The version you wrote today is the same machine with the engine not yet
installed: one resume, the park, and — if the program finished — the
teardown. The final version's resume is a *loop*, because a program's step
can consist of several coroutines running one after another (the program
and its "libc" helpers, Chapter 6). (The park, step (7), is byte-for-byte
the one you wrote: the final loop parks a task the same way.) Four
outcomes of a `resume()` in that final form:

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
4. **The top-level program completed**: the kernel reads the exit code fr
   om `d.promise().ret` and calls `task_terminate` — which is the one half
   of this you have today:

```cpp
void Kernel::task_terminate(Task* t, int code) {
    if (t->co) t->co.destroy();     // destroy the finished coroutine frame
    t->co = TaskCo{};
    t->exited = true;
    t->exit_code = code;
    t->state = TASK_ZOMBIE;         // (Chapters 7–8 add the release of the
                                     //  address space here — there is none yet)
}
```

The idle path (the `if (!t)` block) grows in Chapter 6 with the input-drain
logic — and its final form hit a real bug while we built:

> **Pitfall we hit.** The first version of the idle path broke
> unconditionally when `input_done_ && console.eof` — "no more input, so
> power off." It worked for `echo` tests and silently *killed the OS*
> mid-`ping`: the ping task was blocked in `BLK_PING` waiting for a reply
> that would arrive on a future tick, and the loop powered off before the
> tick came. The fix is the `timer_wake` scan: blocked tasks bound to a
> timer (`BLK_NAP`, `BLK_PING`) reset `quiet_`, so the clock keeps ticking
> until the timer actually fires. A blocked socket (`BLK_SOCKET`) does *not*
> reset the quiet counter — a socket with no pending data and no more input
> is a deadlock, and the test should time out, not hang.

## Booting init

Now we can actually *start* a process. At the end of `boot()`, after the
banner, the kernel creates PID 1. As of this chapter, init has no syscalls
to make (Chapter 5 gives it its first `co_await`) — so the first program
is the most boring program in computing: it exits.

```cpp
// kernel.cpp — the program lives here for now; userland programs get
// their own file (u.h) in Chapter 16. Place this *above* boot() in the
// file: C++ needs the function declared before the call.
TaskCo init_program(Task* me) {
    (void)me;
    co_return SResult{0, nullptr};   // from Chapter 5 on, programs stop
                                      // exiting: they issue syscalls
}
```

And the new end of `boot()` (it replaces Chapter 1's version of the
function — same first lines, new tail):

```cpp
    // ---- first process: init (pid 1) --------------------------------
    Task* init = alloc_task();
    init->pid = 1;
    init->ppid = 0;
    init->prio = 10;
    init->co = init_program(init);
    init->state = TASK_READY;
    ready[init->prio].push_back(init);
    kprint("[ 0.004] starting init (pid 1)\n");

    kprint("[ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.\n");

    if (opt.hw_threads) {
        timer_thr_ = std::thread([this]() {
            while (running_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (halted_) break;
                inject_tick();
            }
        });
        kb_thr_ = std::thread([this]() { this->interactive_keyboard(); });
    }
    return 0;
}
```

> **C++ note.** The `[this]() { ... }` is a *lambda* — an unnamed function
> object — and the `[this]` **capture** list says "close over the address
> of *this* `Kernel`": inside, `running_`, `halted_`, and `inject_tick()`
> refer to this kernel's members. `std::thread t = std::thread(lambda);`
> starts a real host thread running that lambda. These threads are the
> "hardware" of the simulation: the host's thread runtime plays the role
> the machine's interrupt controller would. Notice what they do *not* do —
> they only push events into the inbox. The kernel's own code stays
> single-threaded, which is exactly why the task table never needs a lock.

(Chapters 7–17 fill the boot log between `[ 0.000]` and `[ 0.004]` — the
physical memory, the filesystem, the network; the line for each subsystem
lands with the subsystem.)

The keyboard thread's target, `interactive_keyboard()`, is the one piece of
this chapter that is platform-split. On Windows it polls the host console
(`_kbhit`/`_getch`) and translates the raw bytes:

```cpp
// drivers.cpp - the keyboard thread: the one piece of this chapter that
// is platform-split
#include "kernel.h"
#include <chrono>

#ifdef _WIN32
#include <conio.h>
#else
#include <iostream>   // std::cin for the non-Windows fallback below
#endif

void Kernel::interactive_keyboard() {
#ifdef _WIN32
    while (!halted_) {
        if (_kbhit()) {
            int ch = _getch();
            switch (ch) {
                case '\r':   inject_key("\n");   break;  // Enter -> newline
                case 3:      inject_key("\x03"); break;  // Ctrl+C -> SIGINT
                case 4:      inject_key("\x04"); break;  // Ctrl+D -> EOF
                case 8:
                case 127:    inject_key("\b");   break;  // backspace
                default:
                    if (ch >= 32 && ch < 127) inject_key(std::string(1, (char)ch));
                    break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
#else
    // non-Windows builds: interactive mode is unused (tests inject keys,
    // demos run from a script file)
    (void)std::cin;
    while (!halted_) std::this_thread::sleep_for(std::chrono::milliseconds(50));
#endif
}
```

> **C++ note.** `#ifdef _WIN32 ... #else ... #endif` is the *preprocessor*:
> before the compiler sees the file, one of the two branches is physically
> deleted. Same source, both platforms, each with its own body — the one
> place in this OS that needs it (the test suite gets the same treatment in
> Chapter 21).

> **Map: the boot tail in final form.** Read, do not type — it wires the
> console's standard files, execs the shell, and starts the scripted-input
> feeder thread (the `input` / `input_file` options and `demo.ps1` arrive
> with the console in Chapter 6):
>
> ```cpp
>     // stdin/stdout/stderr = /dev/console (two open file descriptions)
>     File* c0 = open_dev(1, O_RDWR);
>     File* c1 = open_dev(1, O_RDWR);
>     if (!c0 || !c1) { kprint("console init failed\n"); return 1; }
>     init->fd[0] = c0;
>     init->fd[1] = c1;
>     init->fd[2] = c1;
>     c1->refcnt = 2;
>     init->exec_path = "/bin/sh";
>     init->exec_argv = { "sh" };
>     kprint("[ 0.004] starting init: /bin/sh (pid 1)\n");
>
>     // install the shell coroutine via a synchronous execve
>     init->exec_requested = true;
>     if (do_execve(init) != 0) { kprint("execve /bin/sh failed\n"); return 1; }
>     init->state = TASK_READY;
>     ready[init->prio].push_back(init);
>
>     // ---- scripted / demo input ------------------------------------------
>     if (!opt.input.empty()) {
>         for (auto& line : opt.input) console.key(line + "\n");
>         console.mark_eof();
>         input_done_ = true;
>     } else if (!opt.input_file.empty()) {
>         // typed-in feeder thread (demo mode)
>         kb_thr_ = std::thread([this]() {
>             std::FILE* fp = std::fopen(opt.input_file.c_str(), "r");
>             if (!fp) { console.mark_eof(); input_done_ = true; return; }
>             char buf[1024];
>             while (std::fgets(buf, sizeof buf, fp)) {
>                 size_t n = strlen(buf);
>                 while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
>                 std::this_thread::sleep_for(std::chrono::milliseconds(120));
>                 if (halted_) break;
>                 inject_key(std::string(buf, n) + "\n");
>             }
>             std::fclose(fp);
>             console.mark_eof();
>             input_done_ = true;
>         });
>     }
>
>     if (opt.hw_threads) {
>         timer_thr_ = std::thread([this]() {
>             while (running_) {
>                 std::this_thread::sleep_for(std::chrono::milliseconds(10));
>                 if (halted_) break;
>                 inject_tick();
>             }
>         });
>         if (opt.input_file.empty() && opt.input.empty()) {
>             kb_thr_ = std::thread([this]() { this->interactive_keyboard(); });
>         }
>     }
> ```

## Powering off

`run()` ends in `shutdown_all()` — join the host threads, count the live
processes (the OS's own leak detector), and say goodbye:

```cpp
void Kernel::shutdown_all() {
    if (timer_thr_.joinable()) timer_thr_.join();
    if (kb_thr_.joinable()) kb_thr_.join();
    // (Chapter 7 adds the memory statistics; Chapter 15, rootfs.flush())
    u32 alive = 0;
    for (auto& tp : tasks) if (tp && tp->live()) alive++;
    kprint("\n[ shutdown ] %u process(es) still alive at power-off\n", alive);
    kprint("bye.\n");
}
```

> **Pitfall we hit.** The first version of this chapter's power-off
> *hung*. The loop exits when no process is alive — and that exit does
> not come from a `HALT` event, so `halted_` is still false. The keyboard
> thread, however, loops on `while (!halted_)`, and `shutdown_all` joins
> it: the main thread waits for a thread that nobody told to stop. The
> fix is the `halted_ = true` at the end of `run()`, above: *power-off is
> power-off, and the host threads have to be told*. The finished OS keeps
> the same line for the same reason — an interactive `exit` reaches
> power-off through this "no live tasks" path, not through `halt()`.

The `alive` count is the OS's own leak detector: a clean power-off reads
**`0 process(es) still alive`** — and every test asserts exactly that. If
a test ever prints `1 process(es) still alive`, a task leaked, and the
test fails. (The final version of the line adds `, memory: N MB used` when
`phys` arrives in Chapter 7, and `rootfs.flush()` pushes any dirty
filesystem blocks to the disk image in Chapter 15.)

> **Run it.** Build it with the generator your platform has, then run the
> binary it produces:
>
> *Windows (Visual Studio generator):*
>
> ```bat
> cmake -B build -G "Visual Studio 17 2022" -A x64
> cmake --build build --config Release -- /m
> build\Release\mini-os.exe
> ```
>
> *Ubuntu (Unix Makefiles generator):*
>
> ```
> cmake -B build -G "Unix Makefiles"
> cmake --build build
> ./build/mini-os
> ```
>
> Both print the same thing:
>
> ```
>       .===============================.
>       |        M I N I - O S          |
>       |  C++20 kernel, 100 Hz tick    |
>       '==============================='
> [ 0.000] mini-os 1.0 (c++20/x64) booting...
> [ 0.004] starting init (pid 1)
> [ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.
>
> [ shutdown ] 0 process(es) still alive at power-off
> bye.
> ```
>
> That is the whole OS, as of today: it boots, runs one process (which
> exits at once), and powers off. On Windows, anything you type before it
> exits is echoed back — the TTY echo from `on_key`. From Chapter 5 on,
> init stops exiting: it starts asking the kernel for things. (And on a
> Linux build the keyboard thread is the stub from the note above, so
> there is nothing to echo yet — interactive mode on Linux comes with the
> scripted input in Chapter 6.)
>
> **Map: the boot log at the end of the book.** The same binary, after
> all the chapters:
>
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
> 3. Prove the inbox is the whole contract: in `main.cpp`, set
>    `opt.hw_threads = false;` and, after `k.boot()` and before `k.run()`,
>    add a loop that calls `k.inject_tick()` a hundred times. Build and run:
>    the output is identical to interactive mode. What just proved? (The
>    run loop never learns *who* produced a tick — hardware thread, test
>    harness, or a loop in `main` — it only ever drains the inbox.)

Next: [Chapter 5 — The syscall trap](ch05-the-syscall-trap.html).
