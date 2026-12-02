# Chapter 16 — The shell

Everything you have typed at the `mini-os:/ $` prompt so far has gone
through this chapter's code. The shell (`/bin/sh`, `sh_entry`) is the first
*user program* you will study, and it is the payoff of the whole book so
far: it is built *entirely out of the syscalls you have built* —
`read_line` on the console (Chapter 6), `forkprep` + `fork` (Chapter 11),
`execve` (Chapter 12), `waitpid` (Chapter 13), `pipe` (Chapter 14), and
`open` with redirects (Chapter 15). It also has a job no other program
has: it is **pid 1**, started by boot (Chapter 4) and owned by no one.
Building the shell is the "put all the pieces together" moment.

## Starting the shell

Boot (Chapter 4) creates the init task and, as its entry, installs
`sh_entry` via the same `exec` machinery a normal command would use:
`alloc_task`, `do_fork`-style state init, `map_text` for `sh`, and
`t->exec_co = sh_entry(t, argc, argv)`. So the shell is "the program that
boot `exec`'d into pid 1" — not a special kernel thread. Its fd table
starts as `{0: console, 1: console, 2: console}` (Chapter 6), and its
first act is to block in `read_line`. From here on, *you and the shell*
are the two parties at the console; the kernel is only the referee.

The shell's first two syscalls set its signal policy:

```cpp
// shell.cpp — sh_entry
TaskCo sh_entry(Task* me, int argc, const char** argv) {
    (void)argc; (void)argv;

    // signal dispositions
    co_await os::signal(me, SIGINT, (s64)&shell_sigint);
    co_await os::signal(me, SIGCHLD, -2);      // zombies only; waitpid collects
    ...
```

- **`SIGINT` → `shell_sigint`** (a handler, Chapter 13). This is what makes
  Ctrl+C "kill my foreground job" instead of "kill the shell": the *kernel*
  only delivers the signal; the *shell* decides what it means (below).
- **`SIGCHLD` → `-2` (ignore).** The shell never wants a *signal* saying
  "a child died"; it wants to *collect* exit codes via `waitpid`. Ignoring
  `SIGCHLD` means the zombie simply waits for the shell's `waitpid`
  (Chapter 13's "default SIGCHLD = no-op" is the same policy spelled
  differently: here the shell says it explicitly.)

## The main loop

```cpp
    std::string cwd = "/";
    co_await u::w(me, "mini-os shell ready (type 'help' for commands)\n");

    for (;;) {
        std::string prompt = "mini-os:" + cwd + "$ ";
        SResult pw = co_await u::w(me, prompt.c_str());
        if (pw.i < 0) break;

        SResult lr = co_await u::read_line(me, 0, 255);
        if (lr.i == 0) break;                 // EOF: script done / Ctrl+D
        if (lr.i < 0) continue;               // -EINTR (Ctrl+C): show a fresh prompt

        char line[256] = {0};
        co_await os::copyout(me, (u32)(uintptr_t)lr.p, (u32)lr.i, (s64)line);
        std::string l = trim(line);
        if (l.empty()) continue;

        bool background = false;
        if (l.back() == '&') {
            background = true;
            l = trim(l.substr(0, l.size() - 1));
            if (l.empty()) continue;
        }

        std::vector<Cmd> stages;
        std::string err;
        if (!parse_stages(l, stages, err)) {
            co_await u::w(me, ("sh: " + err + "\n").c_str());
            continue;
        }

        // builtins run in the shell itself (no fork, no redirects)
        if (stages.size() == 1 && stages[0].in_file.empty() && stages[0].out_file.empty()) {
            SResult br = co_await run_builtin(me, stages[0].tokens, cwd);
            if (br.i != 1) {
                if (br.i == 2) break;         // exit / reboot
                continue;
            }
        }
        co_await run_stages(me, stages, background);
    }

    co_return SResult{0, nullptr};
}
```

Walk the loop's decisions:

- **`read_line` returns 0 = EOF.** `mark_eof` (Ctrl+D, Chapter 4) or the end
  of a `--script` file. The shell *exits* — for a script, this is how a
  test finishes; for a person, Ctrl+D on an empty line. (The `exit`
  builtin is the orderly version; EOF is the abrupt one.)
- **`read_line` returns < 0** (i.e. `-EINTR`, a Ctrl+C at an *idle*
  prompt). `continue` — print a fresh prompt, read the next line. The
  signal was handled (no foreground jobs → the handler is a no-op, below);
  the loop just recovers.
- **`&` at the end** → background job (no `waitpid`, Chapter 13's
  `bg_jobs` vs `fg_jobs`).
- **Parse** the line into *stages* (pipelines, redirects) — below.
- **Builtin check.** A *single* stage with *no* redirects whose first
  token is a builtin (`cd`, `pwd`, …) runs *inside the shell* — no fork.
  Anything else goes to `run_stages`: fork + exec, the normal path.

> **Design decision. Builtins run *in the shell*, and only without
> redirects.** The guard `stages.size() == 1 && no in_file && no out_file`
> is doing real work. `cd` *cannot* fork: `chdir` changes the *task's*
> `cwd` (Chapter 15), and a forked child's `cwd` dies with the child —
  "the shell's cwd" can only change by the *shell itself* calling
  `chdir`. So `cd` must be a builtin. The same logic applies to `pwd`
  (the shell *remembers* `cwd`; printing it needs no fork) and to `exit`
  (the shell is what exits). The redirect exclusion is a simplification:
  `cd /tmp > log` would fork `cd` as a program (it isn't one — "sh: cd:
  not found"), which is the honest answer for a redirect on a builtin.

## Parsing a line: `Cmd` and `parse_stages`

A *stage* is one command plus its redirects:

```cpp
struct Cmd {
    std::vector<std::string> tokens;
    std::string in_file;     // '<'
    std::string out_file;    // '>' / '>>'
    int out_flags = O_TRUNC; // or O_APPEND
};
```

`parse_stages` splits the line on `|` (a *pipeline*), and within each stage
pulls out the `<`, `>`, `>>` redirects:

```cpp
// Split on '|'; within a stage pull out '<' / '>' / '>>' redirects.
static bool parse_stages(const std::string& line, std::vector<Cmd>& stages, std::string& err) {
    size_t start = 0;
    for (size_t i = 0; i <= line.size(); i++) {
        if (i != line.size() && line[i] != '|') continue;
        std::string seg = trim(line.substr(start, i - start));
        start = i + 1;
        if (seg.empty()) { err = "empty pipeline stage"; return false; }

        Cmd c;
        size_t p = 0;
        while (p < seg.size()) {
            while (p < seg.size() && isspace((u8)seg[p])) p++;
            if (p >= seg.size()) break;
            size_t b = p;
            while (p < seg.size() && !isspace((u8)seg[p])) p++;
            std::string tok = seg.substr(b, p - b);
            if (tok == "<" || tok == ">" || tok == ">>") {
                while (p < seg.size() && isspace((u8)seg[p])) p++;
                size_t b2 = p;
                while (p < seg.size() && !isspace((u8)seg[p])) p++;
                std::string file = seg.substr(b2, p - b2);
                if (file.empty()) { err = "missing file name for redirect"; return false; }
                if (tok == "<") c.in_file = file;
                else { c.out_file = file; c.out_flags = (tok == ">>") ? O_APPEND : O_TRUNC; }
            } else {
                c.tokens.push_back(tok);
            }
        }
        if (c.tokens.empty()) { err = "empty command"; return false; }
        stages.push_back(std::move(c));
    }
    return true;
}
```

It is a hand-rolled tokenizer (no quotes, no `$VAR` — that is the scope
of this shell; see "Your move" for where you would add quotes). The rules
it implements are exactly the Unix rules for the subset:

- `a | b | c` → three stages; each stage's *output* (except the last) is a
  pipe, and stage *i*'s input is stage *i-1*'s pipe read-end.
- `< f` sets `in_file` (stage's stdin comes from file `f`).
- `> f` / `>> f` set `out_file` with `O_TRUNC` / `O_APPEND` (the `>>`
  distinction is the `O_APPEND` flag you fought for in Chapter 6 — the
  shell is where that bug would have *shown up*).
- At most one `<` and one `>` per stage (a second one just overwrites the
  first — the shell doesn't bother erroring on that).

`ls / | cat` parses as `stages = [{tokens:[ls, /]}, {tokens:[cat]}]`.
The *wiring* (who opens the pipe, who inherits which fd) is the next
section — the part that turns a parse tree into a running pipeline.

## `run_stages`: wiring pipes, redirects, and fork

This is the shell's heart — the function that turns `stages` into
processes:

```cpp
static TaskCo run_stages(Task* me, std::vector<Cmd>& stages, bool background) {
    int prev_r = -1;                          // read end of the previous pipe
    std::vector<int> shell_fds;               // fds the shell opened (closed after)
    std::vector<u32> kids;
    char ebuf[96];

    for (size_t i = 0; i < stages.size(); i++) {
        Cmd& c = stages[i];
        int in_fd = -1, out_fd = -1;

        if (i > 0) in_fd = prev_r;
        if (!c.in_file.empty()) {
            SResult o = co_await u::openf(me, c.in_file.c_str(), O_RDONLY);
            if (o.i < 0) {
                snprintf(ebuf, sizeof ebuf, "sh: cannot open '%s'\n", c.in_file.c_str());
                co_await u::w(me, ebuf);
                for (int f : shell_fds) co_await os::close(me, f);
                co_return SResult{0, nullptr};
            }
            in_fd = (int)o.i;
            shell_fds.push_back(in_fd);
        }
        if (i + 1 < stages.size()) {
            SResult sv = co_await u::scratch(me, 8);
            if (sv.i == 0) { co_await u::w(me, "sh: out of memory\n"); co_return SResult{0, nullptr}; }
            SResult pr = co_await os::pipe(me, (u32)sv.i);
            if (pr.i < 0) { co_await u::w(me, "sh: pipe failed\n"); co_return SResult{0, nullptr}; }
            u32 pfd[2] = {0, 0};
            co_await os::copyout(me, (u32)sv.i, 8, (s64)pfd);
            prev_r = (int)pfd[0];
            out_fd = (int)pfd[1];
            shell_fds.push_back(prev_r);
            shell_fds.push_back(out_fd);
        } else if (!c.out_file.empty()) {
            SResult o = co_await u::openf(me, c.out_file.c_str(), O_WRONLY | O_CREAT | c.out_flags);
            if (o.i < 0) {
                snprintf(ebuf, sizeof ebuf, "sh: cannot create '%s'\n", c.out_file.c_str());
                co_await u::w(me, ebuf);
                for (int f : shell_fds) co_await os::close(me, f);
                co_return SResult{0, nullptr};
            }
            out_fd = (int)o.i;
            shell_fds.push_back(out_fd);
        }

        // resolve the program; build the argv blob (u32 argc + NUL strings)
        std::string name = c.tokens[0];
        if (!find_program(basename_of(name).c_str())) {
            snprintf(ebuf, sizeof ebuf, "sh: %s: not found\n", name.c_str());
            co_await u::w(me, ebuf);
            for (int f : shell_fds) co_await os::close(me, f);
            co_return SResult{0, nullptr};
        }
        std::string path = name.find('/') != std::string::npos ? name : "/bin/" + name;
        std::string blob;
        u32 argc32 = (u32)c.tokens.size();
        blob.append((const char*)&argc32, 4);
        for (auto& tk : c.tokens) { blob += tk; blob += '\0'; }

        // user memory: [argv blob][path]
        SResult sv = co_await u::scratch(me, (u32)blob.size() + (u32)path.size() + 1);
        if (sv.i == 0) { co_await u::w(me, "sh: out of memory\n"); co_return SResult{0, nullptr}; }
        u32 base = (u32)sv.i;
        co_await os::copyin(me, (s64)blob.data(), (u32)blob.size(), base);
        co_await os::copyin(me, (s64)path.data(), (u32)path.size() + 1, base + (u32)blob.size());

        SResult fp = co_await os::forkprep(me, base + (u32)blob.size(), (u32)path.size(),
                                           base, (u32)blob.size(), in_fd, out_fd);
        if (fp.i < 0) {
            snprintf(ebuf, sizeof ebuf, "sh: %s: cannot prepare\n", name.c_str());
            co_await u::w(me, ebuf);
            for (int f : shell_fds) co_await os::close(me, f);
            co_return SResult{0, nullptr};
        }
        SResult fr = co_await os::fork(me);
        if (fr.i < 0) {
            co_await u::w(me, "sh: fork failed\n");
            for (int f : shell_fds) co_await os::close(me, f);
            co_return SResult{0, nullptr};
        }
        kids.push_back((u32)fr.i);
        (background ? me->bg_jobs : me->fg_jobs).push_back((u32)fr.i);
        // prev_r (this stage's input pipe) must survive: the next stage's
        // in_fd is exactly this read end.
    }

    // the shell closes every fd it arranged; the children hold their copies
    for (int f : shell_fds) co_await os::close(me, f);

    if (!background) {
        u32 reaped = 0;
        while (reaped < kids.size()) {
            SResult r = co_await os::waitpid(me, -1);
            if (r.i == -(s64)E_INTR) continue;    // signal (Ctrl+C) -> retry
            if (r.i <= 0) break;
            reaped++;
        }
        me->fg_jobs.clear();
    }
    co_return SResult{0, nullptr};
}
```

Walk it stage by stage, because the *fd choreography* is the whole point:

1. **The input.** `if (i > 0) in_fd = prev_r` — stage *i*'s stdin is the
   *read end of the pipe created for stage i-1*. (`prev_r` is set in the
   previous iteration.) A stage with a `< file` redirect gets its stdin
   from the file instead (`openf` + `O_RDONLY`).
2. **The output.** If there is a *next* stage, `os::pipe` creates a pipe:
   `pfd[0]` (read end) becomes `prev_r` — the *next* stage's input — and
   `pfd[1]` (write end) becomes *this* stage's `out_fd`. If there is no
   next stage and there is a `> file` / `>> file`, `openf` with
   `O_WRONLY | O_CREAT | (O_TRUNC or O_APPEND)` (the shell's `>` and `>>`
   are *create-or-truncate* and *create-or-append*, respectively — the
   `O_APPEND` that survived Chapter 6's mask bug).
3. **The argv blob.** `u32 argc` followed by NUL-terminated tokens —
   *exactly* the layout `sc_forkprep` parses (Chapter 11). It and the
   program path (defaulting to `/bin/<name>` when the token has no `/`)
   are `copyin`-ed into the shell's scratch buffer, one after another.
4. **`forkprep` + `fork`.** `forkprep` fills the shell's *staging fields*
   (path, argv, `in_fd`, `out_fd`); `fork` duplicates the shell and *moves*
   the staging to the child (Chapter 11). The child's `kernel_fork_entry`
   then `dup2`s `in_fd → 0`, `out_fd → 1`, closes the rest, and `execve`s
   the staged program. The shell's job is *done* for this stage: record
   the pid in `kids` and in `fg_jobs`/`bg_jobs`.
5. **The close barrier.** After *all* stages have been forked, the shell
   closes *every fd it opened* (`shell_fds`). The children hold *their*
   references (the `File`s are refcounted, Chapter 14); the shell's
   references are just the "I arranged it" copies.
6. **The wait.** For a foreground pipeline, `waitpid(-1)` until every kid
   is reaped. For background (`&`), no wait — the job runs on its own and
   the shell's `jobs` builtin (below) reports on it.

> **Design decision. The shell closes *its* pipe ends *after forking all
> stages* — and the pipeline's liveness is exactly the set of fds still
> open.** This is the "both sides must close, or the pipe lives forever"
> rule from Chapter 11, on the shell's side. Trace `cat f | wc` with the
> close *missing*: the shell forks `cat` (child A holds the write end) and
> `wc` (child B holds the read end), and the shell *keeps* its own copies
> of both ends. When `cat` exits and closes *its* write end, the pipe's
> write side is **not** closed — the shell still holds a reference (the
> `PipeDev::close` guard, Chapter 14: the end dies only at the *last*
> reference). `wc` never sees EOF, the pipeline hangs, and the shell's
> `waitpid` never completes. The close barrier is what turns "the writer
> exited" into "the pipe's write side is *actually* closed." (And note the
> barrier is *after the loop*, not per-stage: the read end `prev_r` of
> stage *i*'s pipe must still be open when stage *i+1* is forked, because
> that child's `in_fd` is *that fd* — the `File` must exist when the child
> is `fork`ed, or `dup2(in_fd, 0)` would close a bad fd.)

> **Pitfall we hit — the `waitpid` loop and `Ctrl+C`.** The first
> foreground-wait was `while (reaped < kids.size()) { SResult r =
> co_await os::waitpid(me, -1); if (r.i <= 0) break; reaped++; }` — no
> `EINTR` branch. The symptom: Ctrl+C during a *long* foreground job
> (`stress 999999`) killed the job (the `shell_sigint` handler ran,
> Chapter 13), but the shell's `waitpid` came back with `-EINTR` (a signal
> interrupted the blocked wait, Chapter 4/13), hit `r.i <= 0`, and
> `break`-ed *without* reaping the child. The shell printed its prompt,
  but the killed child sat as a **zombie forever** (its status never
> collected; `jobs` pruned it from the list, but the PCB lingered until
> the shell exited). The test that caught it: `run "stress 200 & "
> "kill... Ctrl+C"...; ps` asserted `live_tasks()` / no `Z` after the
> foreground job was interrupted. The fix is the one branch:
> `if (r.i == -(s64)E_INTR) continue;` — a signal during a wait is "retry
> the wait," not "give up on the wait." **`-EINTR` on `waitpid` means
> "someone interrupted you," never "no more children"** — the loop's
> `reaped < kids.size()` is the only "done" condition.

## The builtins

`run_builtin` handles the commands that *must* run in the shell (above):

```cpp
// returns: i == 0 handled (stay), 1 not a builtin (try as a program), 2 exit
static TaskCo run_builtin(Task* me, std::vector<std::string>& toks, std::string& cwd) {
    const std::string& cmd = toks[0];
    ...
    if (cmd == "cd") {
        std::string target = toks.size() > 1 ? toks[1] : "/";
        SResult sv = co_await u::strva(me, target.c_str());
        SResult r = co_await os::chdir(me, (u32)sv.i, (u32)target.size() + 1);
        if (r.i < 0) {
            snprintf(ebuf, sizeof ebuf, "cd: %s: no such directory\n", target.c_str());
            co_await u::w(me, ebuf);
        } else {
            SResult gc = co_await os::getcwd(me, me->scratch_va + 64, 256);
            if (gc.i > 0) {
                char buf[288] = {0};
                co_await os::copyout(me, me->scratch_va + 64, (u32)gc.i, (s64)buf);
                cwd = buf;
            }
        }
        co_return SResult{0, nullptr};
    }

    if (cmd == "pwd") {
        std::string s = cwd.empty() ? "/" : cwd;
        s += "\n";
        co_await u::w(me, s.c_str());
        co_return SResult{0, nullptr};
    }

    if (cmd == "echo") {
        std::string s;
        for (size_t i = 1; i < toks.size(); i++) { if (i > 1) s += " "; s += toks[i]; }
        s += "\n";
        co_await u::w(me, s.c_str());
        co_return SResult{0, nullptr};
    }
    ...
```

- **`cd`.** `os::chdir` changes the *shell's* `cwd` in the kernel
  (Chapter 15); then `getcwd` reads the kernel's *canonical* path back and
  the shell *remembers* it in its local `cwd` string (for the prompt:
  `mini-os:/etc$`). Note the kernel is the source of truth for `cwd`; the
  shell's string is just its *display* copy.
- **`pwd` / `echo`.** Print the remembered `cwd` / join the tokens with
  spaces + newline. (`echo` *also* exists as `/bin/echo` — the builtin is
  just faster; you can force the program version with `echo > x` ... no,
  you can't, because of the redirect guard; `echo` here is the builtin.)
- **`exit`.** Kill every live child (foreground *or* background): `os::ps`
  (a `PsInfo` per task: pid, ppid, comm, state, …) into a scratch buffer,
  `copyout` it, and `SIGKILL` every task whose `ppid` is the shell and
  whose state isn't already `Z` (zombie). Then return `2` ("exit").
- **`reboot`.** `me->k->halt()` — the kernel's `halted_` flag; the run loop
  exits, `shutdown_all` flushes the disk image, the process powers off
  (Chapter 4).
- **`jobs`.** Prune `fg_jobs`/`bg_jobs` (drop pids that are zombies —
  already exited), then print `[fg] pid N` / `[bg] pid M` lines.
- **`help`.** The command list.
- **Anything else** returns `1` ("not a builtin") — the main loop then
  falls through to `run_stages`, which tries it as a *program*
  (`find_program` → "sh: X: not found" if there's no `/bin/X`).

> **Design decision. `jobs` *prunes* rather than *waits*.** A job that has
> exited (zombie) is removed from `fg_jobs`/`bg_jobs` by `jobs` itself —
  not by the kernel, which has no "job" concept (Chapter 13: the kernel
> only knows `ppid` and zombies). The *shell* is the only thing that knows
> what a "job" is; the kernel gives it the raw facts (`ps`, zombie
> states) and the shell maintains the list. This is the recurring split:
> **kernel = mechanism (PCB, pid, state), shell = policy (what a job is,
> which ones Ctrl+C touches).**

## Ctrl+C, end to end

You have now seen every half of Ctrl+C in a different chapter. Here is the
*whole* thing, in order, for `Ctrl+C` while `stress 999999` runs in the
foreground (the shell is blocked in `waitpid`):

1. The keyboard driver turns the key into `\x03` (Chapter 4); `on_key`
   (kernel.cpp) sees it:
   ```cpp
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
   ```
   Here `console.rd_wait` is *null* (the shell finished reading the line a
   while ago) — the shell is `BLK_WAITPID` — so the *loop* finds the shell
   and `SIGINT`s it. (When you press Ctrl+C *at the prompt*,
   `console.rd_wait` *is* the shell (blocked in `read_line`), and the first
   branch fires instead. Same signal, two entry points.)
2. `do_kill(shell, SIGINT)` (Chapter 13): pushes `SIGINT` onto the shell's
   `pending_sig`, `clear_waiters`, `wake_blocked` — the shell is ready.
3. The run loop's next step for the shell: `had_sig = true`, and
   **`deliver_signals` runs *first*** (kernel.cpp, step 4): the shell's
   `SIGINT` disposition is the `shell_sigint` handler → it runs,
   `SIGKILL`ing `stress` (pushed to `stress`'s `pending_sig`) and
   clearing `fg_jobs`.
4. Then the run loop's EINTR substitution (Chapter 4): `had_sig &&
   pending.i == SC_BLOCKED` → `pending = -EINTR`. The shell's `waitpid`
   resume *sees* `-EINTR`.
5. The shell's loop: `if (r.i == -(s64)E_INTR) continue;` → `waitpid(-1)`
   again. `stress`'s own next step delivers its `SIGKILL`
   (`deliver_signals` → `task_terminate(137)` → zombie → parent blocked in
   `waitpid` → collect + wake, Chapter 13). The shell gets
   `{pid(stress), 137}`, `reaped++`, loop done, `fg_jobs.clear()`.
6. The prompt returns. `^C` was echoed in step 1. Total: the *job* died,
   the *shell* lived, and the shell *reaped* what it killed.

The ordering in step 3 (handler *before* the `-EINTR` return) is why the
shell can `continue` and immediately find the zombie: the kill already
happened. If the EINTR returned *before* the handler ran, the shell's
retry would block (the job still alive) — and the next Ctrl+C would kill a
shell that was already mid-recovery. **Deliver-then-EINTR is the
"the effect precedes the notification" order** (Chapter 4's "signals at
resume boundaries," made concrete).

## `exit`: leaving cleanly

Two ways the shell ends: `exit` (orderly) and EOF/Ctrl+D (abrupt, the
main-loop `break`). The *orderly* one is the `exit` builtin (above):
`SIGKILL` every live child, then `co_return` — which runs
`task_terminate` on the shell (Chapter 13): close its fds (the console
`File`s drop to zero refcount, Chapter 6), release its pages, and —
crucially — the shell's *children* are now **orphans** (`ppid` gone), so
`reap_zombies` collects them (Chapter 13's orphan rule). After the shell
is gone, no live task remains, the run loop's idle check
(`any_live`, Chapter 4) sees zero, and (in test mode) the machine powers
off cleanly — "0 process(es) still alive." That clean power-off is what
every test asserts, and it is the shell's `exit` + the kernel's orphan
reaping working together.

> **Run it.** The shell is the OS. Boot, and:
>
> ```
> mini-os:/$ help
> mini-os shell - commands:
>   builtins : cd, pwd, echo, exit, help, reboot, jobs
>   programs : ls cat ps meminfo netstat sleep date uname ping udpecho
>              echo mkdir rmdir rm mv httpd wget stress mallbench fsbench
>   syntax   : cmd | cmd, < in > out >> append, cmd & (background)
>   signals  : Ctrl+C kills the foreground job, Ctrl+D exits the shell
> mini-os:/$ cd /etc
> mini-os:/etc$ ls
> hosts
> hostname
> mini-os:/etc$ cd /
> mini-os:/$ ls /bin | head -8
> cat
> echo
> ...
> mini-os:/$ stress 999999 &
> [1] started (pid 3)
> mini-os:/$ jobs
>   [bg] pid 3
> mini-os:/$ kill 3 15        (if you have a kill program) / Ctrl+C the fg version
> ```
>
> (The pipeline `ls /bin | head -8` is *two* processes and *one* pipe —
> Chapter 14's `PipeDev` is the handoff. The `&` job goes into `bg_jobs`;
> `jobs` reports it; it survives a Ctrl+C aimed at the *foreground*.)

> **Your move.**
> 1. Trace `ls /tmp > /tmp/out.txt` through `run_stages`. How many
>    `open`/`pipe` syscalls does the shell issue? Which fd does the child's
>    `out_fd` end up as after `kernel_fork_entry`'s `dup2`? (`open` ×1
>    (the `>` target), `pipe` ×0 (single stage). The child's `out_fd` is
>    the opened file's fd; `dup2(out_fd, 1)` makes fd 1 the file, and the
>    `close(3..)` loop drops the shell's original fd. The child's stdout
>    *is* `/tmp/out.txt`.)
> 2. Why does `run_stages` build the argv blob *in the shell's scratch*
>    (user memory) and `copyin` it, instead of staging it in the kernel
>    (PCB) directly? (Because `sc_forkprep` *reads* the argv through the
>    MMU (`cp_from_user`) — the ABI is "the user hands the kernel a VA +
>    length" (Chapter 5/11). The shell is a *user* of the syscall; it
>    can't write the PCB. The scratch buffer is its user-memory
>    staging area, and `copyin` is how user data crosses into the kernel.)
> 3. Add a `kill <pid> <sig>` *program* (not builtin): it would need
>    `os::kill`. Now: why is `cd` impossible as a *program*, but `kill`
>    fine? (`cd` must change the *caller's* `cwd` — only a builtin runs in
>    the caller's context; a forked `cd` program changes the *child's*
>    cwd, which dies with it. `kill` only *sends* a signal (a kernel
>    syscall) — it doesn't need the caller's address space or cwd, so a
>    forked child doing it works. "Must run in the caller's context" =
>    builtin; "just a syscall" = program.)

Next: [Chapter 17 — The wire](ch17-the-wire.html).
