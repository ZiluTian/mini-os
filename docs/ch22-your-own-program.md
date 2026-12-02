# Chapter 22 — Your own program

Up to here, every program you have seen — `sh`, `cat`, `ping`, `httpd` —
came *with* the OS. This chapter crosses the line: you will write a
program that this operating system did not ship with, teach the kernel to
run it, and watch it work through a *pipeline*. By the end, "writing an
OS" and "writing a program *for* an OS" will be two halves of one
activity, because you will have done both.

## The contract: one signature, one currency

Every user program in this OS has the *same shape*:

```cpp
TaskCo entry(Task* me, int argc, const char** argv);
```

- **`me` is your PCB** — the kernel hands you a pointer to your own
  process control block (pid, fd table, page tables, signals, the lot).
  It is *explicit* in the signature on purpose: in this OS there is no
  hidden "current process" in user code. If you want to know *who you
  are*, the kernel *tells you* — the same as `getpid()` being a call,
  not a variable.
- **`argc`/`argv`** — the arguments, NUL-terminated strings in *your*
  address space (the shell staged them there, below).
- **The return is an exit code.** You finish with
  `co_return SResult{code, nullptr};` — `0` for success, nonzero for
  failure, exactly like a real program's `exit()`.
- **Your *currency* is the syscall.** A program may do exactly one thing
  on its own: `co_await` an `os::` call (or a `u::` helper, which is
  just a coroutine built on them). It cannot touch the task table, the
  wire, the page tables, or another process's memory. *That* is the whole
  user/kernel boundary, stated in one line: **user code is a coroutine
  that talks to the kernel only through syscalls.**

Every `co_await os::...` in that sentence is doing the job a *trap
instruction* does on a real machine. Keep the mapping in view while you
read the chapter — it is the honest version of "what a syscall *is*":

| this OS | a real machine |
| --- | --- |
| `co_await os::read(...)` | `int 0x80` / `syscall` — the *trap* |
| `Kernel::dispatch(t)` | the kernel's syscall handler |
| `SResult` | the return value in the registers |
| the run loop's coroutine swap | the *context switch* |
| `TASK_BLOCKED` + `wake_task` | putting a thread to sleep / waking it |
| page tables + `mmu_touch` | user/kernel address-space separation |

The simulation is *concrete* where the real thing is a *law of physics*:
you can read the swap, step through it, and — as this chapter ends —
*test* it.

## Step 1: a five-line program

The smallest program that is a *program* (arguments, output, an exit
code):

```cpp
// programs.cpp
static TaskCo hello_main(Task* me, int argc, const char** argv) {
    std::string s = "hello";
    for (int i = 1; i < argc; i++) { if (i > 1) s += " "; s += argv[i]; }
    s += ", mini-os\n";
    co_await u::w(me, s.c_str());      // u::w = write the string to fd 1
    co_return SResult{0, nullptr};
}
```

That is the entire program. Three things to notice:

1. **It is a coroutine, and it *suspends* at the write.** The `co_await`
   hands control to the run loop, which runs the *kernel's* write path
   (through fd 1's vop — the console, or a pipe, or a file: the program
   does not know or care). This is the "every syscall suspends" rule
   (Chapter 5) in its purest form.
2. **It uses `u::w`, not a raw write.** The `u::` helpers (u.h) are the
   userland *libc*: they wrap the raw syscalls and handle the parts every
   program would otherwise repeat — the *scratch buffer* (a page in your
   own brk heap, Chapter 9/10), the copy-in (host string → *your* memory,
   through the MMU), and the write *loop* (a `write` may transfer fewer
   bytes than asked; loop until done). You *will* write the raw version
   in Step 2 — first learn the sugar, then see what it is made of.
3. **The exit code is `SResult.i`.** `co_return SResult{0}` = "I
   succeeded." The kernel records it in your PCB (`exit_code`), and your
   parent's `waitpid` reads it (Chapter 13).

Now *register* it. The registry (programs.cpp) is a table of
`{name, description, entry}`:

```cpp
std::vector<Program> g_programs = {
    {"sh",        "the mini-os shell", sh_entry},
    {"echo",      "print the arguments", echo_main},
    ...
    {"hello",     "say hello (hello [words...])", hello_main},   // + your line
    {"upper",     "uppercase stdin", upper_main},                 // + (Step 2)
};
```

Rebuild, boot, and type:

```
mini-os:/$ hello world from you
world from you, mini-os
mini-os:/$ hello
, mini-os
```

*(Yes — `hello` with no arguments prints `, mini-os`. That is `argc == 1`
doing exactly what the code says. A program is not magic: it does what
you wrote, including the parts you forgot.)*

## The registry, the "binary", and why both exist

`find_program("hello")` (programs.cpp) walks that table. But *running* a
program goes through a second structure — a **file**. At boot,
`populate_bin` (process.cpp) *stamps* every registered program into
`/bin` as a file:

```cpp
void Kernel::populate_bin() {
    ...
    for (int i = 0; i < (int)g_programs.size(); i++) {
        const Program& p = g_programs[i];
        u32 f = 0;
        if (rootfs.create_in(bin_ino, p.name, &f) == 0 && f) {
            std::vector<u8> bin;
            build_binary(p, i, bin);
            rootfs.write_data(rootfs.ino(f), 0, bin.data(), (u32)bin.size());
        }
    }
}
```

and `build_binary` writes the **MPB1** format — the smallest possible
"executable":

```
"MPB1" | u32 registry index | u32 rodata length | rodata bytes
  4 B         4 B                4 B              rlen B
```

The magic tag, the *index* of the program in `g_programs`, and its read-
only data (page-padded, Chapter 12). That is *all* a "binary" is in this
OS — 12 header bytes plus rodata.

`do_execve` (process.cpp) is what runs one, and the first thing it does
is *load the file* — through the *filesystem*:

```cpp
int Kernel::do_execve(Task* t) {
    const char* slash = strrchr(t->exec_path.c_str(), '/');
    std::string name = slash ? slash + 1 : t->exec_path;
    ...
    int pidx = -1;
    for (int i = 0; i < (int)g_programs.size(); i++)
        if (strcmp(g_programs[i].name, name.c_str()) == 0) pidx = i;
    if (pidx < 0) return -E_NOENT;

    // load the "binary" from /bin/<name>
    Inode* bin = nullptr;
    if (rootfs.resolve(1, t->exec_path.c_str(), &bin, &last) != 0 || !bin)
        return -E_NOENT;
    std::vector<u8> binbytes;
    ...
    if (binbytes.size() < 12 || memcmp(binbytes.data(), "MPB1", 4) != 0)
        return -E_NOEXEC;
    u32 idx = 0, rlen = 0;
    memcpy(&idx, binbytes.data() + 4, 4);
    memcpy(&rlen, binbytes.data() + 8, 4);
    if (idx != (u32)pidx || binbytes.size() < 12u + rlen) return -E_NOEXEC;
```

Walk the failure modes: the *name* is unknown → `-E_NOENT`; the *file*
doesn't exist → `-E_NOENT`; the file exists but isn't MPB1, or its
*index doesn't match* the registry entry → `-E_NOEXEC`. A program that
*corrupted its own `/bin` file* gets refused.

> **Design decision. *Why a "binary" at all* — the registry already knows
> every program.** Two reasons, both load-bearing. (1) **Exec must go
> through the *filesystem*.** If `execve` just looked at `g_programs`,
> then `/bin` would be *cosmetic* — `ls /bin` would show files that no
> longer have anything to do with what actually runs. With MPB1, the file
> *is* the program: the kernel *resolves a path, reads a file, parses a
> format, and validates it* — the exact job of a loader, at the scale we
> can afford. (2) **It gives exec *failure modes*.** `-E_NOEXEC` on a
> corrupt file, `-E_NOENT` on a missing one — the errnos from Chapter 2
> now mean something for `exec`, and a test can check them. The *format*
> is deliberately tiny: "magic + index" is the *minimum* an executable
> format can be. Real ELF is the same *idea* at a real machine's scale —
> a file the kernel *parses, validates, and maps* (ELF maps *code*; MPB1
> maps *rodata* and runs *coroutines*, because that is what our "code"
> is). Both answers to "why does a program live on disk?" are: **so that
> "run a program" is a filesystem operation, not a compiler artifact.**

After the load, `do_execve` *tears down and rebuilds* the process
(identity unchanged, address space and program replaced):

```cpp
    // tear down the old address space
    release_task_pages(t);
    t->pt.clear();
    t->heap_brk = HEAP_LO;
    ...
    // close fds 3..MAXFD-1 (0/1/2 are inherited)
    for (int i = 3; i < MAXFD; i++) {
        if (!t->fd[i]) continue;
        File* f = t->fd[i];
        t->fd[i] = nullptr;
        if (f->vops && f->vops->close) f->vops->close(f);
        if (--f->refcnt == 0) kheap.release((u8*)f);
    }

    // map the (shared) text segment
    if (map_text(t, name, rodata.data(), (u32)rodata.size()) != 0)
        return -E_NOMEM;

    // reset process state
    for (int i = 0; i < NSIG + 1; i++) t->sig_action[i] = -1;
    t->pending_sig.clear();
    ...
    t->argv_store = t->exec_argv;
    ...
    // the new program's coroutine (installed by the run loop)
    t->exec_co = prog.entry(t, t->argc, t->argv_ptr.data());
    t->exec_co.promise().self = t;
    t->state = TASK_READY;
    return 0;
}
```

Note what *survives* the exec: the **pid**, the **parent**, the **fd
table's 0/1/2** (and whatever 0/1/2 *point at* — set by the shell,
below), the *priority*. Everything else — page tables, heap, signal
handlers, the old coroutine — is *gone*, replaced. This is the POSIX
`exec` semantics, exactly: *same process, new program*.

And the run loop *swaps the frame* (kernel.cpp) — the "context switch"
row of the table, made visible:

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

The old coroutine (suspended at the `execve` call) is *destroyed*; the
new one *starts at its top* — `hello_main`'s first line — on the next
step. One `ctx_sw++`, and `cat` is `hello`.

## How `sh` actually launches it

You type `hello world`. The shell (Chapter 16) does *not* "start"
anything directly — it *forks* and lets the *child* exec (the fork/exec
split, Chapter 11), wiring the pipeline as it goes (`run_stages`,
shell.cpp):

1. **Resolve.** `find_program(basename_of("hello"))` — not found →
   `sh: hello: not found`. Then the path: a name with no `/` becomes
   `"/bin/" + name`.
2. **Stage the argv in *user* memory.** A blob — `u32 argc` followed by
   the NUL-terminated strings — is `copyin`'d into the shell's scratch
   buffer, next to the path string. *Arguments travel as bytes in a page
   table you own*, not as kernel pointers.
3. **`forkprep(path, argv_blob, in_fd, out_fd)`** tells the kernel: "my
   next child will exec *this*, with stdin = *this* fd, stdout = *that*
   fd" (the pipe ends or redirect files the shell opened, above).
4. **`fork`.** The child starts in `kernel_fork_entry` (task.cpp) — the
   kernel's *generic* "what a forked child does before exec":

```cpp
TaskCo kernel_fork_entry(Task* me) {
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
    // drop the extra fds the parent arranged (pipe ends, redirect files)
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

Read the *order* — it is the pipeline's whole plumbing:
**`dup2` the arranged fd onto 0 and 1 *first*** (so the new program's
stdin/stdout are the pipe or the file), **close the extra fds** (3 and
up — the shell's copies of the pipe ends; the *descriptions* live on
through 0/1's references, Chapter 14), **then exec**. And the exit
codes: `126` = "invoked, but it couldn't be exec'd" (the `dup2` failed),
`127` = "not found" (the `execve` failed) — the *POSIX* conventions,
kept for the same reason the errnos were (Chapter 2): so the numbers
*mean something* to a program that checks them.

> **Design decision. *Close 3..MAXFD-1; keep 0/1/2.*** A program starts
> *fresh* except for what the shell *explicitly handed it*: stdin, stdout
> (and stderr — here the same `File` as stdout, `fd[2] == fd[1]`,
> Chapter 6). If exec closed *all* fds, the pipeline's `dup2`-onto-0/1
> would be dead on arrival (the shell closes its *own* copies of the pipe
> ends right after forking — the *children's* 0/1 are what keeps the
> descriptions alive). "Everything is closed at exec *except* what was
> deliberately inherited" is POSIX's *close-on-exec* rule, and it is the
> reason a pipeline is *wired before* the program starts, not after.

## Step 2: a real program — `upper`

`hello` wrote a constant. A *real* program transforms *input* into
*output*. Here is `upper`: read **stdin** (fd 0) until EOF, print it
uppercased on **stdout** (fd 1). Written with the *raw* syscalls, no
`u::` sugar, so you can see every joint:

```cpp
static TaskCo upper_main(Task* me, int, const char**) {
    SResult sv = co_await u::scratch(me, 256);
    if (sv.i == 0) co_return SResult{1, nullptr};     // OOM
    u32 va = (u32)sv.i;
    for (;;) {
        // one byte at a time: the fd may hold several lines at once, and
        // a chunked read would swallow past the first newline
        SResult r = co_await os::read(me, 0, va, 1);
        if (r.i < 0) {
            if (r.i == -(s64)E_INTR) continue;        // interrupted: retry
            co_return SResult{1, nullptr};
        }
        if (r.i == 0) break;                          // EOF
        char c = 0;
        co_await os::copyout(me, va, 1, (s64)&c);     // your memory -> host
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        co_await os::copyin(me, (s64)&c, 1, va);      // host -> your memory
        SResult wr = co_await os::write(me, 1, va, 1);
        if (wr.i < 0) {
            if (wr.i == -(s64)E_INTR) continue;
            co_return SResult{1, nullptr};
        }
    }
    co_return SResult{0, nullptr};
}
```

Walk the joints, because each one is a chapter:

- **`u::scratch(me, 256)`** — a *page* in your own brk heap (Chapter 9/10),
  cached in the PCB (`scratch_va`) so the loop reuses it. This is the
  program's *only* user memory; everything it does happens through a VA
  in it.
- **`os::read(me, 0, va, 1)`** — the *trap*. The kernel runs fd 0's vop
  `read`: if the console/pipe/file has bytes, they are *copied into
  `va`* (through `mmu_touch`, Chapter 8 — the page is faulted in if
  needed); if not, the vop returns `FILE_BLOCK`, the kernel blocks you
  (`BLK_CONSOLE` for the console, `BLK_PIPE` for a pipe), and *wakes you
  when data arrives* (Chapter 6/14). **Your program blocks in `read`
  exactly as `httpd` blocks in `accept`** — the machinery is one.
- **The `-EINTR` retry** — *the Chapter 16 rule*, now in *your* code: a
  signal (Ctrl+C) can interrupt a blocking read; `-EINTR` means *"retry
  the read,"* never *"stop."* (If you omit it, your `upper` dies on
  Ctrl+C *leaving its pipe half-drained* — the pipeline's other end gets
  a `SIGPIPE` it shouldn't have.)
- **`copyout` / `copyin`** — the two directions of the *copy* through the
  MMU (Chapter 8): the byte *in your page* comes out to a host `char`,
  the uppercased byte goes back *in*. A program never sees kernel
  pointers; it sees *its own VAs*.
- **`os::write(me, 1, va, 1)`** — the other trap; fd 1's vop writes it
  (the console prints it; a pipe passes it to the *next* stage; a
  redirect puts it in a *file*). Same call, three machines.

And the registration line from Step 1: `{"upper", "uppercase stdin",
upper_main},`. Rebuild, boot:

> **Run it.**
>
> ```
> mini-os:/$ echo hello | upper
> HELLO
> mini-os:/$ cat /etc/hosts | upper
> LOCALHOST 127.0.0.1
> REMOTE 192.168.1.2
> MINI-OS 192.168.1.1
> mini-os:/$ echo pipeline! | upper | cat
> PIPELINE!
> ```
>
> The *second* line is the one to look at: `cat /etc/hosts | upper` ran
> your program on a *file's* contents (the `<` of the pipe, Chapter 16) —
> and it printed three *uppercase* lines, because your program read them
> *one byte at a time* through the *same* `os::read` it would use on the
> keyboard. **The program did not change; the *fd 0* did.** That
> sentence — "the program did not change; the fd did" — is *all of*
> "everything is a file" (Chapter 14), now something you *built*.

Notice what *didn't* appear anywhere: "if stdin is a console, do X; if a
pipe, do Y." *There is no branch.* The fd *is* the abstraction; your
program is its client. This is the design goal of the whole I/O part,
reached from the *user* side this time (Chapters 14–15 reached it from
the kernel side).

## Now test your program

Chapter 21's harness is the natural end of this chapter — a new program
is *tested like everything else*:

```cpp
TEST(upper_pipeline) {
    Booted b({ "echo hello | upper", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "HELLO");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}
```

```
[ RUN  ] upper_pipeline
  PASS upper_pipeline

43 test(s) run, 0 failure(s)
```

*(43, now — you added one.)* Your program is *part of the OS*, and the
OS *proves* it works, in both configurations, against the same invariants
(`no hang, nothing leaked`) as the kernel itself. When you wrote `upper`,
you didn't just write a program — you extended the *machine*, and the
suite is the receipt.

> **Design decision. *Programs are coroutines in one process* — the
> honest version of "user mode."** On a real machine, "user program"
> means a *separate address space* the CPU can only reach through
> *privilege levels* and *traps*. Here, every "program" is a *C++20
> coroutine in the one process that is the kernel* — but the *discipline*
> is the real one: it touches only its own VAs (enforced by the MMU,
> Chapter 8), talks only through syscalls (the only way out of the
> coroutine), and gets a *fresh* address space per exec (Chapter 12).
> What's *missing* is the *hardware* (no privilege bits, no fault to
> another address space — a bug in a "program" faults the *whole*
> process, which is why the test suite's job is so much heavier here,
> Chapter 21). Chapter 23 lists the gap explicitly; for now, hold the
> mapping from the top of the chapter in your head: **the coroutine is
> the user program; the `co_await` is the trap; the swap is the context
> switch.** The *design* is identical; the *mechanism* is honest about
> being a simulation.

> **Your move.**
> 1. **Write `seq`** — `seq N` prints the integers `1..N`, one per line
>    (parse `N` with the `is_num` helper, programs.cpp; loop with
>    `u::puts`). Then run `seq 1 5 | cat` and `seq 1 3 | upper`. (You
>    have now built a *generator* — a program whose entire output is
>    *data for another program*, the most common shape in any Unix
>    toolbox.)
> 2. **Write `count`** — `count <file>` prints the file's *byte* and
>    *line* counts, using *raw* syscalls only (`u::strva` + `os::open` +
>    a chunked `os::read` loop + `os::close` — *no* `u::file_read`),
>    checking every `SResult` for `-errno` (Chapter 2's discipline).
>    Verify: `count /etc/hosts` (the answer is in the file — count it
>    yourself first; a program you can't *check* is a program you don't
>    have).
> 3. **Trace an interactive `upper`.** Run *just* `upper` (no pipe) in a
>    boot with a scripted session: it *blocks* in `read` until a line is
>    "typed." Where exactly is it blocked (which `block_reason`, which
>    `rd_wait` points at it)? What *wakes* it (`ConsoleDev::key` →
>    `wake_task` → the blocked `read` *re-runs*)? And when the script
>    runs out of input (`eof`), what does `read` return, and what does
>    your program do? (Answer: `BLK_CONSOLE` with the console as
>    `block_key`; `0` = EOF; the loop `break`s and `co_return`s `0`. You
>    have now traced a *blocking I/O* lifecycle end-to-end — the same
>    trace, run on the *kernel side*, is Chapters 6 and 14.)
> 4. **(Hard) Kill `upper` mid-pipeline.** In a script, start
>    `cat /etc/hosts | upper &`, then kill the *upper* child (find its
>    pid with `ps`), and watch what happens to the *writer* (`cat`).
>    (Killing `upper` closes its copy of the pipe's *read* end
>    (task-termination closes fds, Chapter 13); `cat`'s next `write`
>    hits a pipe with no reader → the kernel queues it `SIGPIPE` and
>    returns `-E_PIPE` (Chapter 13/14) → `cat`'s default action is to
>    die: `cat (pid N) terminated by signal 13`. **A dead reader
>    *kills its writer* — that is the pipe's whole contract, and you
>    just watched your own program participate in it.**)

Next: [Chapter 23 — From simulation to silicon](ch23-from-simulation-to-silicon.html).
