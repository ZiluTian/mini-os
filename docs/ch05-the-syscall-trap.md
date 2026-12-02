# Chapter 5 — The syscall trap

Chapter 4 showed the loop; this chapter shows what the loop is *driving*.
The question is the oldest one in OS design: **how does a running program
hand itself, its state, and its request to the kernel — and get the answer
back?**

On x86, the answer is `syscall`: user code puts the syscall number in
`rax`, the arguments in the other registers, executes the instruction, and
the CPU traps into the kernel's entry point. The kernel switches to kernel
mode, reads the registers, does the work, writes the result back into
`rax`, and `sysret` jumps the user code back to the instruction after
`syscall`. The user's register file, program counter, and stack are all
preserved — that is what "returning from a syscall" means.

We are building the OS in C++, so there is no `syscall` instruction and no
register file to trap out of. But we *do* have a language feature that is
exactly "pause this function, preserve every local variable and the return
address, and be resumed later with a result": **the coroutine**. And we have
a mechanism that is exactly "a function can say *suspend me, the driver
will resume me*": **`co_await`**.

So the trap is a `co_await`. Let's build it, piece by piece.

## The return type of a syscall

A syscall result is one of three things: a value (a byte count, an fd, a
pid), an error, or *"no result yet — I'm blocked."* One type, three states:

```cpp
struct SResult { s64 i; u8* p; };
// pending-value sentinel: a blocking syscall has no result yet. The kernel
// turns this into -EINTR when a signal interrupts the blocked task, or
// replaces it with the real result when the resource becomes available.
constexpr s64 SC_BLOCKED = -32000;
```

`SResult{0}` is "success, value 0"; `SResult{-(s64)E_NOENT}` is "failed";
`SResult{SC_BLOCKED}` is "park me." `SC_BLOCKED` is deliberately outside the
errno range (the largest errno we use is `E_NOTCONN = 113`), so it can
never collide with a real error. The `p` half of `SResult` exists because a
few syscalls (e.g. `readdir`) hand back a pointer *into kernel memory the
task must consume before its next step*; most return `nullptr`.

> **Design decision. One type for success, failure, and "wait."** A real OS
> returns `rax` (a single integer) from a syscall; blocking is not a
> *return value* but a *state* — the kernel just does not `sysret` and
> parks the task. We have to encode "park me" *as a value*, because the
> coroutine has to return something to the kernel's `dispatch`. Hence the
> sentinel. It is the price of the model, and it is paid in exactly one
> place: the run loop, which checks `pending.i == SC_BLOCKED` (Chapter 4).

## The promise: the coroutine's "kernel-side state"

Every OS coroutine in this OS uses one promise type. The promise is the
coroutine's *machine state* — the thing the kernel reads and writes when it
drives the coroutine:

```cpp
struct TaskPromise {
    Task* self = nullptr;      // the owning Task (set by the kernel)
    TaskCo parent = {};        // coroutine that co_awaited us (empty for programs)
    SResult value{};           // value delivered on resume (read by await_resume)
    SResult ret{};             // the co_return value (final result of this frame)

    TaskCo get_return_object() {
        return TaskCo{std::coroutine_handle<TaskPromise>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend()   noexcept { return {}; }
    // co_return writes to `ret`, NOT to `value`: the kernel reuses `value` as
    // the resume-delivery channel (it writes the next pending value into it
    // before every resume, which would clobber a result stored there).
    void return_value(SResult v) { ret = v; }
    void unhandled_exception();  // kernel panic
};
```

Four decisions, each load-bearing:

- **`initial_suspend = suspend_always`.** A freshly-created coroutine does
  *not* start running when it is created. It suspends at entry, and the
  handle is returned to whoever created it. This is what lets the kernel
  *create* a program's coroutine (at `execve` time) without running it —
  the kernel decides when the program's first instruction executes.
- **`final_suspend = suspend_always`.** When the coroutine's body
  `co_return`s, it does not destroy itself; it suspends at the end, with
  `done() == true`. This gives the kernel a chance to *read the exit code*
  (`promise().ret`) and *destroy the frame* on its own schedule (in
  `task_terminate`). If `final_suspend` were `suspend_never`, the coroutine
  would free its own frame mid-return — and the kernel would be reading a
  destroyed promise.
- **`return_value` writes to `ret`, not `value`.** This is the subtle one,
  and it is worth the full paragraph it gets: the kernel reuses `value` as
  the *delivery channel*. Before every `resume()`, the loop writes
  `d.promise().value = t->pending` (the result of the last syscall, or the
  next value to hand over). If a program's `co_return(SResult{42})` wrote
  into `value`, the kernel's next delivery would clobber the `42` *before*
  the reader saw it, and worse, a `co_return` in a helper would write into
  the channel the *next* resume uses. So: `value` is **in**, `ret` is
  **out**. The comment in the source says exactly this; keep it.
- **`unhandled_exception` is a kernel panic.** If user code throws, the
  promise calls `unhandled_exception`, which `kprint`s and halts the OS. In
  a real OS a segfault in user space kills *the process*, not the machine;
  here, a C++ exception escaping a coroutine would corrupt the kernel's
  assumptions about the frame's lifetime, so the safe move is to stop
  everything and say so. (In practice our user programs never throw — the
  `u::` helpers check every syscall result — but the panic path exists and
  the tests can trigger it.)

## The handle: what the kernel drives

`TaskCo` wraps a `std::coroutine_handle<TaskPromise>` and adds two things
the model needs: a back-pointer to the owning task (`own`) and an `operator
bool` (is there a live frame?). Its most important method is
`await_suspend`, which is how a coroutine can *suspend itself*:

```cpp
struct TaskCo {
    using promise_type = TaskPromise;
    std::coroutine_handle<TaskPromise> h = {};
    Task* own = nullptr;                 // task owning us (set in await_suspend)

    TaskCo() = default;
    TaskCo(std::coroutine_handle<TaskPromise> x) : h(x) {}

    TaskPromise& promise() const { return h.promise(); }
    void resume() { h.resume(); }
    bool done() const { return h.done(); }
    explicit operator bool() const { return static_cast<bool>(h); }
    // ...
    // awaiter: co_await helperCoro  (defined after struct Task)
    bool await_ready() const noexcept { return false; }  // kernel-driven: always suspend
    bool await_suspend(std::coroutine_handle<TaskPromise> outer) noexcept;
    SResult await_resume() noexcept;
};
```

`TaskCo` is **itself awaitable** — `co_await someTaskCo` suspends the
*calling* coroutine and hands the awaited coroutine to the kernel as a
"helper" (the `parent` link, Chapter 6). That is how userland "libc"
functions are built: they are coroutines, and a program `co_await`s them
just as it `co_awaits` a syscall. (More on that in Chapter 6.)

## The syscall awaiter: the trap

Now the trap itself. A syscall is *not* a function call — it is a
**suspension plus a request**. So it is expressed as an *awaiter*, and the
"system call" is the `co_await` on it:

```cpp
struct SyscallAwaiter {
    u32 num; s64 a0, a1, a2, a3; Task* t;
    std::coroutine_handle<TaskPromise> self;   // set in await_suspend

    bool await_ready() noexcept { return false; }
    bool await_suspend(std::coroutine_handle<TaskPromise> h) noexcept;
    SResult await_resume() noexcept {
        return self.promise().value;  // result the kernel stashed on resume
    }
};
```

And the "syscall instruction" — the thing user code actually writes:

```cpp
namespace os {
    // the fundamental syscall: co_await os::sys(me, NUM, a0..a3)
    inline auto sys(Task* t, u32 num, s64 a0 = 0, s64 a1 = 0, s64 a2 = 0, s64 a3 = 0) {
        return SyscallAwaiter{num, a0, a1, a2, a3, t};
    }

    // convenience wrappers (all return SResult via co_await)
    inline auto read(Task* t, int fd, u32 va, u32 n)   { return sys(t, SYS_READ, fd, va, n); }
    inline auto write(Task* t, int fd, u32 va, u32 n)  { return sys(t, SYS_WRITE, fd, va, n); }
    inline auto fork(Task* t)                          { return sys(t, SYS_FORK); }
    // ... one wrapper per syscall ...
}
```

So a user program does:

```cpp
SResult r = co_await os::write(me, 1, (u32)va, 5);
```

and the "trap" is this `await_suspend`:

```cpp
inline bool SyscallAwaiter::await_suspend(std::coroutine_handle<TaskPromise> h) noexcept {
    self = h;
    h.promise().self = t;           // register the owning task (helper or program)
    t->cur_syscall = num;
    t->sc_a[0] = a0; t->sc_a[1] = a1; t->sc_a[2] = a2; t->sc_a[3] = a3;
    t->drive = TaskCo(h);         // innermost suspended coroutine
    t->sc_pending = true;         // the kernel must dispatch this syscall
    return true;                  // suspend; the kernel takes over
}
```

Read it line by line — it is the entire user→kernel handoff:

1. `self = h` — remember *which* coroutine made the call (its frame).
2. `h.promise().self = t` — stamp the promise with its owning task.
3. `t->cur_syscall = num; t->sc_a[0..3] = ...` — **the arguments and the
   number are copied into the PCB.** This is the equivalent of "user code
   puts the syscall number in `rax` and the arguments in `rdi/rsi/rdx/rcx`."
   The kernel's `dispatch` (Chapter 4) reads exactly these fields. The
   coroutine's own `SyscallAwaiter` is *not* read by the kernel — the PCB
   is the ABI.
4. `t->drive = TaskCo(h)` — the PCB now records the *innermost* suspended
   coroutine. (Usually the program itself; if we are in a helper, the
   helper. The run loop resumes `drive`.)
5. `t->sc_pending = true` — the flag that tells the run loop "a syscall is
   on the table; dispatch it."
6. `return true` — **suspend.** Control leaves the coroutine. The C++
   runtime saves every local variable, the return address, and the
   `co_await` expression's state. From this moment until the kernel
   `resume()`s the coroutine, *nothing in this task's world happens.*

And the return path:

```cpp
    SResult await_resume() noexcept {
        return self.promise().value;  // result the kernel stashed on resume
    }
```

When the kernel resumes the coroutine (after `dispatch` has written the
result into `t->pending` and the loop has copied it into
`d.promise().value`), `await_resume` is called and the `co_await` expression
evaluates to `SResult{...}`. User code then does what any program does:
check the result.

> **Design decision. The trap is a *suspension*, not a *call*.** A tempting
> alternative is "just call a kernel function": `SResult r =
> kernel.read(fd, va, n)`. It is shorter, and it works for *blocking*
> syscalls — but it does not work for *blocking* ones in the OS sense: a
> `read` from an empty pipe must **not** run the pipe's read *inline*; it
> must park the task until a writer arrives. A plain function call has no
> "park and come back later" option. The awaiter gives us exactly that:
> `await_ready` *always* returns `false`, so every syscall — even a
> trivially-fast `getpid` — goes through the kernel's `dispatch`. The
> kernel is the only path. That is the whole point of the trap: *user code
> cannot do kernel work; it can only request it, and the kernel answers at
> its own pace.*
>
> The cost: `getpid` now costs a suspension, a PCB write, a `dispatch`
> lookup, and a resume — instead of a `return pid`. In a real OS, a
> `getpid` is a single register read in the kernel. Here it is a few
> microseconds of host time. We accept it, because the *structure* is what
> teaches the model: every syscall, no matter how trivial, crosses the
> user/kernel boundary through the same trap.

## `g_minos_task`: "who am I?"

There is one more global in `task.h`, and it is the key to the whole helper
mechanism (Chapter 6) — so we need it now:

```cpp
// The Task whose coroutine code is executing right now (set by the kernel
// before every resume; nullptr outside the run loop). Helper coroutines are
// started while the parent's body is mid-execution, so a helper cannot find
// its owning Task through its own (not-yet-registered) promise: the awaiters
// read this global instead.
extern Task* g_minos_task;
```

The run loop sets `g_minos_task = t` before every `resume()` and clears it
after. So *inside any coroutine body*, `g_minos_task` is "the task this
body is running as." A top-level program can also find its `Task*` (it is
passed as the first parameter to the entry, `Task* me`), but a *helper*
coroutine is created *mid-execution* — its promise is not registered yet,
and it does not get a `me` parameter. It reads `g_minos_task`. This is why
the awaiters (above) stamp `h.promise().self = t` / `g_minos_task` at
`await_suspend` time: the coroutine that is *about to suspend* knows who it
is; the one that is *just being created* does not.

## A complete syscall, end to end

Let's trace `write(1, buf, 5)` — the program writing `hello` to the console
— from user code to result. This is the trace you should be able to do in
your head for *any* syscall.

**User code** (a program, a coroutine, running as task `t`):

```cpp
SResult r = co_await os::write(me, 1, (u32)va, 5);
```

1. `os::write` builds a `SyscallAwaiter{SYS_WRITE, 1, va, 5, 0, me}`.
2. `co_await` calls `await_ready()` → `false` → then `await_suspend(h)`.
3. `await_suspend`: `t->cur_syscall = SYS_WRITE`, `t->sc_a = {1, va, 5, 0}`,
   `t->drive = h`, `t->sc_pending = true`, `return true`. **The program is
   now suspended.** Its locals (`va`, `me`, the `r` that is not yet
   assigned) are parked in its frame.
4. Control returns to the **run loop** (Chapter 4), which is in the
   `for(;;)` inside "run one step of t." It sees `!d.done()` and
   `t->sc_pending`, so:

   ```cpp
   t->sc_pending = false;
   t->pending = dispatch(t);        // run the awaited syscall
   ```

5. `dispatch` → `sc_write`:

   ```cpp
   SResult Kernel::sc_write(Task* t, s64 a0, s64 a1, s64 a2, s64) {
       int fd = (int)a0;
       va_t va = (va_t)a1;
       u32 n = (u32)a2;
       if (fd < 0 || fd >= MAXFD || !t->fd[fd]) return SResult{-(s64)E_BADF, nullptr};
       File* f = t->fd[fd];
       if (n == 0) return SResult{0, nullptr};
       if (n > 0x100000) n = 0x100000;
       u8* tmp = kheap.alloc(n);
       if (!tmp) return SResult{-(s64)E_NOMEM, nullptr};
       if (!cp_from_user(this, t, va, tmp, n)) { kheap.release(tmp); return SResult{-(s64)E_ACCES, nullptr}; }
       s64 r = (f->vops && f->vops->write) ? f->vops->write(f, t, tmp, n) : 0;
       if (r == File::FILE_BLOCK) {
           t->blk_buf = va;
           t->blk_n = n;
           t->blk_write = true;
           kheap.release(tmp);
           return SResult{SC_BLOCKED, nullptr};
       }
       kheap.release(tmp);
       return SResult{r, nullptr};
   }
   ```

   Note the *shape* — every `sc_*` follows it: **validate the fd →
   validate the length → stage the data in a kernel buffer → call the
   vop → either block or return the count.** `cp_from_user` is the MMU's
   "copy user memory into kernel space" (Chapter 8) — it walks the task's
   page tables and copies *through* them, so a bad `va` is caught as
   `-E_ACCES` here, not as a crash later. `f->vops->write` is the VFS
   dispatch to the file's driver (console, pipe, filesystem, socket —
   Chapters 6, 14, 20). For a console write, the vop appends the bytes to
   the output sink and returns `n`.
6. `sc_write` returns `SResult{5}` (5 bytes written). The loop has
   `t->pending = {5, nullptr}` and `t->state == TASK_RUNNING` (the write
   did not block), so it `break`s out of the inner `for(;;)`.
7. End of step (Chapter 4): the task is `RUNNING`, so the loop parks it as
   `READY`, decrements `slice`. If `slice` is now 0, it goes to the back of
   its queue; otherwise it stays in `current_`.
8. **Next loop iteration** (or the same task's next step, if it kept its
   quantum): the loop picks `t` again, sets
   `d.promise().value = t->pending` (`{5}`), and calls `d.resume()`.
9. The coroutine resumes *inside* `await_resume` — no, *from* it: the
   `co_await` expression evaluates to `await_resume()`, which reads
   `self.promise().value` = `{5}`. `r = {5}`. The program continues with
   `r.i == 5`.

That is the whole round trip. **Every syscall in the OS is this sequence**,
differing only in what `sc_*` does and whether it returns a value or
`SC_BLOCKED`.

## The blocking path: `SC_BLOCKED`

Now the case that makes this a *real* OS. `sc_read` from an empty pipe:
the vop returns `File::FILE_BLOCK` (a sentinel, `-1000`, defined in
`fs.h`), and:

```cpp
    if (r == File::FILE_BLOCK) {
        t->blk_buf = va;
        t->blk_n = n;
        t->blk_write = false;
        // (blk_file was set by the vop)
        kheap.release(tmp);
        return SResult{SC_BLOCKED, nullptr};
    }
```

The task now has: `pending = SC_BLOCKED`, `blk_file` = the pipe's `File`,
`blk_buf`/`blk_n` = the user buffer and length. The loop parks it:
`state = TASK_BLOCKED` (set by the vop's `block_task` call), `current_ =
nullptr`. **The task is asleep. Nothing in its frame runs. Its `co_await`
is still "pending" in the C++ sense — the frame is suspended, and nobody
is going to `resume()` it until something wakes it.**

Something *does* wake it: a writer fills the pipe, the pipe's `write` vop
sees `rd_wait` (the blocked reader) and calls `k->wake_task(t)`:

```cpp
// Waking a blocked read/recv is not enough: the syscall's result is t->pending,
// so the kernel re-runs the vop on the task's behalf and stores its return
// value. If the resource is still empty the vop re-blocks the task (in which
// case we must NOT unblock it).
void Kernel::wake_task(Task* t) {
    if (t->state != TASK_BLOCKED) return;
    if (t->blk_file) {
        File* f = t->blk_file;
        bool is_write = t->blk_write;
        t->blk_file = nullptr;
        t->blk_write = false;
        s64 r = File::FILE_BLOCK;
        u8* tmp = kheap.alloc(t->blk_n);
        if (tmp) {
            if (is_write)
                r = f->vops->write ? f->vops->write(f, t, tmp, t->blk_n) : 0;
            else
                r = f->vops->read  ? f->vops->read (f, t, tmp, t->blk_n) : 0;
            if (r > 0 && cp_to_user(this, t, t->blk_buf, tmp, (u32)r))
                t->pending = SResult{r, nullptr};
            kheap.release(tmp);
        }
        if (r == File::FILE_BLOCK) {
            // still no data: the vop re-registered the waiter; leave blocked
            return;
        }
    }
    t->block_reason = BLK_NONE;
    t->state = TASK_READY;
    t->slice = QUANTA;
    ready[t->prio].push_back(t);
}
```

**This is the "waking is more than re-queueing" idea.** A blocked read is
not "put the task back on the ready queue and let it re-issue the read."
The read *already happened* — the task asked for data, it is here now. So
the kernel **re-runs the vop on the task's behalf**, copies the result into
the *original* user buffer (`t->blk_buf`), and stores the count in
`t->pending`. Then it wakes the task. When the task's coroutine resumes,
its `co_await os::read(...)` evaluates to the *actual byte count* — the
task never re-issues the read; it *resumes with the answer*.

The `FILE_BLOCK` re-check handles the race: between the writer's `wake_task`
and the vop re-run, another reader may have taken the data (a pipe has one
reader at a time here, but the discipline is the same). If the re-run
returns `FILE_BLOCK` again, `wake_task` *leaves the task blocked* — it does
not put a starving task on the ready queue.

> **Pitfall we hit.** The first `wake_task` just called `wake_blocked` —
> "re-queue the task." The reader's `co_await` then resumed with
> `pending` still equal to `SC_BLOCKED`, and the reader's `u::read_line`
> treated `-32000` as "0 bytes, not EOF, try again" — a *livelock*: the
> reader was ready, ran, saw no data, blocked again, got woken, ran, saw no
> data… forever, with the pipe full and the data unread. The fix is the
> re-run: the wake *completes the I/O*, and the task resumes with a real
> count. (The second half of the fix — `clear_waiters` before any wake of a
> signaled or killed task, so a device never holds a stale waiter — is in
> `do_kill`, Chapter 13.)

## What "user memory" means in this OS

One more convention before the next chapter, because every syscall touches
it. User code never passes *host pointers* to the kernel. It passes
**virtual addresses** (`va_t`, a `u32`) into *its own* address space (the
map from Chapter 2: heap at `0x01000000`, etc.). The kernel copies data
across the boundary through the MMU:

- `cp_from_user(k, t, va, kbuf, n)` — copy `n` bytes *from* task `t`'s VA
  `va` *into* kernel buffer `kbuf`, walking `t->pt` page by page. Returns
  `false` (and the syscall returns `-E_ACCES`) if any page is not present.
- `cp_to_user(k, t, va, kbuf, n)` — the reverse.

This is the *substance* of the user/kernel memory wall: user "pointers"
are VAs into a private, MMU-checked space; the kernel's own buffers are
host `std::vector` memory; and the two only meet through these two
functions. The userland "libc" (Chapter 6) builds a `scratch` buffer in the
task's heap to stage strings, because user code cannot hand a
`std::string`'s internal pointer to the kernel — it can only hand a VA.

> **Your move.**
> 1. Trace `getpid` end to end (it is the trivial case): user code,
>    `await_suspend`, `dispatch` → `sc_getpid` (a one-liner: `return
>    SResult{t->pid, nullptr};`), park, resume, `await_resume`. Where is the
>    "kernel mode" of this OS? (Everywhere `dispatch` runs — that *is*
>    kernel mode. User mode is "a coroutine body executing.")
> 2. Why does `await_ready` *always* return `false`? What would the model
>    lose if, say, `getpid`'s awaiter returned `true` (i.e. did *not*
>    suspend)? (You would bypass the kernel entirely for that syscall — no
>    `dispatch`, no `SC_BLOCKED` path, no `pending`/`value` delivery. The
>    trap stops being universal, and the "the kernel is the only driver"
>    invariant gets an exception. Exceptions to invariants are how OS bugs
>    are born.)
> 3. In `sc_write`, why is there a `kheap.alloc(n)` staging buffer at all —
>    why not pass `tmp` straight to the vop from user memory? (The vop runs
>    *kernel* code on *user* data. If a vop (or a future one) dereferenced
>    a user pointer without the MMU, a bad VA would corrupt the kernel. The
>    staging copy is the "all user data is copied in through the MMU before
>    any kernel code touches it" invariant, paid per syscall.)

Next: [Chapter 6 — The console & blocking](ch06-the-console-and-blocking.html).
