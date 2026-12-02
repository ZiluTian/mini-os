# Chapter 12 — exec

`fork` made a second process; `exec` makes that process *a different
program*. The Unix contract:

> **`execve(path, argv)`** replaces the calling process's *image* with the
> program named by `path`. The *process* is the same — same PID, same
> parent, same file descriptors 0/1/2 (unless the caller rearranged them
> first, as the child did in Chapter 11) — but the *code*, the *data*, and
> the *address space* are the new program's. On success it does not return
> (the new program is now running); on failure it returns an error.

In this OS, "replacing the image" has a very concrete shape, because our
"binaries" are not ELF files with relocations and a program counter — they
are **coroutines compiled into the host executable**, identified by a
*registry index*, with a small *rodata* blob that becomes the process's
shared, read-only text segment. This chapter builds the loader: it reads a
"binary" off the filesystem, verifies it, maps its text, tears down the old
address space, and installs the new program's coroutine.

## The "binary": MPB1

A program's "on-disk binary" lives at `/bin/<name>` and is a tiny header
plus read-only data:

```
offset  size  field
0       4     "MPB1"   (magic)
4       4     registry index (u32)  — which entry in g_programs this is
8       4     rodata length (u32)
12      N     rodata bytes (the program's read-only data / description)
```

The registry is the kernel's table of *built-in programs* (`programs.cpp`):

```cpp
struct Program {
    const char* name;
    const char* desc;
    TaskCo (*entry)(Task*, int, const char**);   // the coroutine entry
};
extern std::vector<Program> g_programs;
```

Each entry has a `name` (`"cat"`, `"sh"`, `"httpd"`, …), a `desc` (a short
string — it doubles as the program's *rodata* in the binary), and an
`entry` — a *function pointer to the program's coroutine*. `g_programs` is
what `populate_bin` (at boot) stamps into `/bin` as MPB1 files:

```cpp
static void build_binary(const Program& p, int idx, std::vector<u8>& out) {
    out.assign(4, 0);
    out[0] = 'M'; out[1] = 'P'; out[2] = 'B'; out[3] = '1';
    u32 idx32 = (u32)idx;
    out.insert(out.end(), (u8*)&idx32, (u8*)&idx32 + 4);
    u32 rlen = (u32)strlen(p.desc);
    out.insert(out.end(), (u8*)&rlen, (u8*)&rlen + 4);
    out.insert(out.end(), p.desc, p.desc + rlen);
}

void Kernel::populate_bin() {
    u32 bin_ino = 0;
    std::vector<DirEnt> ents;
    rootfs.readdir(rootfs.ino(1), ents);
    for (auto& e : ents) if (strcmp(e.name, "bin") == 0) bin_ino = e.ino;
    if (!bin_ino) rootfs.mkdir_in(1, "bin", &bin_ino);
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

At boot, `populate_bin` walks the registry and writes an MPB1 file for each
program into `/bin`. So `/bin/cat`, `/bin/ls`, … are *real files on the
filesystem* — you can `ls /bin`, `cat /bin/echo` (and see the MPB1 bytes),
and the `exec` loader reads them *from disk*. The "binary" is a *stub*: it
does not contain *code* (the code is the coroutine, compiled into the host
executable, addressed by the registry index) — it contains an *identity*
(index) and *read-only data* (the desc). That is the honest shape of a
"program" in a coroutine OS: **the code is a function pointer; the
"binary" is a record of which function, plus its rodata.**

> **Design decision. "Binaries" are registry-index + rodata, not machine
> code.** A real `exec` loads an ELF, relocations and all, and jumps to a
> program counter in *new* memory. We can't do that: our "programs" are
> C++ coroutines already compiled into the host binary; there is no
> *separate* code to load. So the "binary" file is a *pointer by
> convention* to a registry entry (the index) plus a *rodata* blob (the
> desc) that we map as the process's text segment. The loader's job is
> therefore: **verify the file is a valid MPB1 stub for a *known* program,
> and map its rodata as the (shared, read-only) text.** The "code" part of
> the exec is just "call the registry entry's coroutine." This is the
> closest honest analog to `exec` the coroutine model allows, and it keeps
> the *filesystem* real (you genuinely load a file off disk) while the
> *code* is a function pointer.

## `do_execve`: the loader

`sc_execve` calls `do_execve` (`process.cpp`). This is the whole exec:

```cpp
int Kernel::do_execve(Task* t) {
    const char* slash = strrchr(t->exec_path.c_str(), '/');
    std::string name = slash ? slash + 1 : t->exec_path;
    if (name.empty()) return -E_NOENT;

    int pidx = -1;
    for (int i = 0; i < (int)g_programs.size(); i++)
        if (strcmp(g_programs[i].name, name.c_str()) == 0) pidx = i;
    if (pidx < 0) return -E_NOENT;
    const Program& prog = g_programs[pidx];

    // load the "binary" from /bin/<name>
    Inode* bin = nullptr;
    std::string last;
    if (rootfs.resolve(1, t->exec_path.c_str(), &bin, &last) != 0 || !bin)
        return -E_NOENT;
    if (bin->type != 1) return -E_NOTDIR;
    std::vector<u8> binbytes;
    if (bin->size > 0) {
        binbytes.resize(bin->size);
        rootfs.read_data(bin, 0, binbytes.data(), bin->size);
    }
    if (binbytes.size() < 12 || memcmp(binbytes.data(), "MPB1", 4) != 0)
        return -E_NOEXEC;
    u32 idx = 0, rlen = 0;
    memcpy(&idx, binbytes.data() + 4, 4);
    memcpy(&rlen, binbytes.data() + 8, 4);
    if (idx != (u32)pidx || binbytes.size() < 12u + rlen) return -E_NOEXEC;
    u32 pages = (rlen + PAGE - 1) / PAGE;
    std::vector<u8> rodata(binbytes.begin() + 12, binbytes.begin() + 12 + rlen);
    rodata.resize(pages * PAGE, 0);   // TextPool::get copies whole pages

    // tear down the old address space
    release_task_pages(t);
    t->pt.clear();
    t->heap_brk = HEAP_LO;
    t->prog_name.clear();
    t->text_pages = 0;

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
    t->exited = false;
    t->exit_code = 0;
    t->block_reason = BLK_NONE;
    t->cur_syscall = 0;
    t->scratch_va = 0;
    t->scratch_len = 0;
    t->fg_jobs.clear();
    snprintf(t->comm, sizeof t->comm, "%s", name.c_str());

    t->argv_store = t->exec_argv;
    t->argv_ptr.clear();
    for (auto& s : t->argv_store) t->argv_ptr.push_back(s.c_str());
    t->argc = (int)t->argv_store.size();
    t->exec_requested = false;
    t->exec_path.clear();
    t->exec_argv.clear();
    t->exec_in = -1;
    t->exec_out = -1;

    // the new program's coroutine (installed by the run loop)
    t->exec_co = prog.entry(t, t->argc, t->argv_ptr.data());
    t->exec_co.promise().self = t;
    t->state = TASK_READY;
    return 0;
}
```

Walk it in the order it happens, because the *order* is the correctness:

1. **Resolve the name.** `name` is the last path component (`/bin/echo` →
   `echo`). Find it in the registry (`pidx`). If the *name* is unknown,
   `-E_NOENT` (you can't exec a program that isn't built in). (This is the
   "is this a real program?" check — the registry is the set of known
   programs.)
2. **Load the file.** `rootfs.resolve` walks the path to the inode; read
   the whole file into `binbytes`. (The file is tiny — header + desc — so
   reading it whole is fine.)
3. **Verify.** `bin->type != 1` (not a regular file) → `-E_NOTDIR`.
   `size < 12` or magic ≠ `"MPB1"` → `-E_NOEXEC` (not a valid "binary").
   Then the *crucial* check: `idx != pidx` → `-E_NOEXEC`. **The file's
   claimed registry index must match the registry index of the *name* you
   resolved.** This is the exec's *integrity* check: you can't `exec`
   `/bin/echo` if the file at `/bin/echo` actually *claims* to be
   `/bin/sh` (a different index). The file and the name must *agree*. (This
   is our analog of "the ELF's program header must be sane" — a corrupted
   or mismatched "binary" is refused, not run.)
4. **Prepare the rodata.** `rodata` is the file's bytes after the header;
   pad it to a whole number of pages (`rodata.resize(pages * PAGE, 0)`)
   because `TextPool::get` copies *whole* pages (Chapter 10). (If the rodata
   is, say, 40 bytes, it still maps 1 page — the last 4056 bytes are zeros.
   That is correct: a "text page" is a page, and the program's rodata is
   the first 40 bytes of it.)
5. **Tear down the old address space.** `release_task_pages(t)` — give back
   *every* frame the old image mapped (Chapter 10: text → pool, COW →
   unshare, private → free). `t->pt.clear()`, `heap_brk = HEAP_LO`,
   `prog_name`/`text_pages` cleared. The old program's memory is *gone*.
   (This is the "replace" in "replace the image" — the old address space is
   not *kept*; it is *released*.)
6. **Close fds 3..MAXFD.** The *new* program inherits fds 0/1/2 (the
   standard streams, which the child arranged in Chapter 11) but *not* the
   extra fds the shell/parent opened (pipe ends, redirect files). Closing
   them here (in the *exec*, not just the child policy) is the *belt-and-
   suspenders*: even if the child policy didn't close them (a custom
   policy), the exec does. (The child policy *does* close them too, Chapter
   11 — the two are redundant on purpose: a leaked fd is a bug, and we
   close it *twice*.)
7. **Map the new text.** `map_text` (Chapter 10): for each page of the
   rodata, `textpool.get` (sharing the frame with any other process running
   the same program) and map it at `TEXT_LO + i*PAGE`, read-only.
8. **Reset process state.** Signal dispositions → default; pending signals
   cleared; `exited`/`exit_code` reset; blocking state cleared; scratch
   buffer dropped (the new program gets a *fresh* scratch, Chapter 6);
   `fg_jobs` cleared (the new program is not a shell); `comm` = the new
   name. The *argv* is installed from the staging (`exec_argv` →
   `argv_store`/`argv_ptr`/`argc`), and the staging is *consumed*
   (cleared).
9. **Install the new coroutine.** `t->exec_co = prog.entry(t, argc,
   argv_ptr)` — call the registry entry's *factory* to create the new
   program's coroutine (it suspends at `initial_suspend`, Chapter 5). The
   run loop (Chapter 4, step 5) will *swap* the old frame for `exec_co` on
   the next step. `t->state = TASK_READY` — the exec is staged; the swap
   happens in the loop.

`do_execve` returns 0 (success) or a negative errno. `sc_execve` returns
that as the `SResult`. (On success, the *child* never sees the return — the
run loop swaps the frame and the new program runs. On *failure*, the child
sees the errno and exits 127, Chapter 11.)

## The frame swap (revisited)

The exec's *effect* on the coroutine is the run loop's step 5 (Chapter 4):

```cpp
        if (t->exec_co) {
            for (auto& h : t->helpers) h.destroy();
            t->helpers.clear();
            if (t->co) t->co.destroy();
            t->co = t->exec_co;
            t->exec_co = TaskCo{};
            t->drive = t->co;
            t->sc_pending = false;
            t->state = TASK_READY;
            t->slice = QUANTA;
            current_ = t;
            ctx_sw++;
            continue;
        }
```

The old top-level frame (suspended at the `execve` syscall) and any live
helper frames are *destroyed*; `exec_co` becomes the new `co`; `drive` points
at it; and the loop `continue`s, so the *next* step resumes the *new*
program. The PID, the PCB, the fd table (0/1/2), and the *process* all
survive; only the *code* (the coroutine frame) and the *address space*
(remapped in `do_execve`) change. That is `exec`: **same process, new
image.**

> **Design decision. `exec` releases the *old* address space before mapping
> the *new* text.** The order (teardown → map) matters: if we mapped the new
> text *first*, the task would briefly have *two* text segments (old +
> new), and the old one's COW pages would still be referenced — a transient
> over-mapping. Tearing down first means the task has *no* text during the
> swap, and the new text is mapped cleanly. (The window is one kernel
> step; no other code runs the task in between, so the "no text" state is
> safe.) The alternative — map-then-teardown — would require the old and
> new text to not overlap in VA (they don't: both are at `TEXT_LO`), so it
> would *also* work, but teardown-first is the *simpler* invariant: "after
> this step, the address space is exactly the new program's."

## What `exec` does *not* change

For completeness, the things that *survive* an exec (the Unix contract):

- **PID and PPID.** The process is the same process.
- **fds 0/1/2.** The standard streams (the child arranged them, Chapter 11).
  (fds 3+ are closed, above.)
- **cwd.** The current working directory (not reset by exec — a program
  exec'd from a directory stays in it).
- **The *process's* signal *mask* and *pending* signals.** (Dispositions are
  reset to default, above — but a *blocked* signal mask is preserved. We
  don't build signal *masking* (blocking a signal), so this is vacuous
  here, but the contract is noted.)
- **The *parent's* view of the child.** The parent still `waitpid`s the same
  PID; the child's *exit code* (when it eventually exits) is whatever the
  *new* program returns.

> **Pitfall we hit — the `rodata.resize` to a page boundary.** The first
> `do_execve` passed the rodata *as-is* to `map_text`, without the
> `rodata.resize(pages * PAGE, 0)`. A program whose desc was, say, 40 bytes
> would have `pages = 1` but only 40 source bytes; `TextPool::get` does
> `memcpy(dst, src + page_idx * PAGE, PAGE)` — copying a *whole* 4096-byte
> page from a 40-byte source — reading 4056 bytes *past* the end of the
> `rodata` vector (a host heap buffer over-read). It "worked" for small
> descs (the over-read hit adjacent host memory, often zeros), but it was
> UB and *flaked* under the test suite (a different host layout, the over-
> read hit non-zero garbage, and the program's rodata — which the *text
> segment* exposes — was corrupted). The fix: `rodata.resize(pages * PAGE,
> 0)` — pad the source to a whole number of pages *before* the page-granular
> `memcpy`. **When you copy in page units, the *source* must be page-aligned
> in length** — or the last partial page reads past the end.

> **Run it.** `exec` is the most-verified part of the OS, because *every
> command* is an exec. Boot, `ls /bin` (you'll see the MPB1 stubs), then
> `cat /bin/echo` (you'll see the raw MPB1 bytes — the magic, the index,
> the desc length, the desc). Then `echo hi` (an exec of `/bin/echo`). The
> "binary" is a *file on the disk* that the loader *reads and verifies* —
> the filesystem and the exec are genuinely connected.

> **Your move.**
> 1. A program's desc is 3000 bytes. How many text pages does it map, and
>    how many bytes of the last page are the desc vs. zero padding? (`pages
>    = (3000 + 4095)/4096 = 1` page; the desc is 3000 bytes, the last page's
>    other 1096 bytes are zero padding. Now try a 5000-byte desc: 2 pages,
>    first page full, second page 904 bytes of desc + 3192 padding.)
> 2. Why does `do_execve` check `idx != pidx` (the file's claimed index
>    vs. the name's index) *and not just* check the magic? What attack or
>    corruption does the index check catch that the magic doesn't? (The
>    magic says "this is an MPB1 file." The index check says "this MPB1 file
>    is the *right* program." A file with a valid magic but the *wrong*
>    index — e.g. `/bin/echo` whose content claims to be `/bin/sh` — would
>    otherwise exec *sh* when you asked for *echo*. The index check is the
>    "the file and the name agree" integrity check.)
> 3. After a successful `exec`, the new program's `argv` is `["cat",
>    "/tmp/x"]` (from the shell's `forkprep`). Where does the new program
>    *read* its `argv` from? (From `t->argv_ptr`/`t->argc`, installed in
>    step 8 — and the entry coroutine is called with
>    `prog.entry(t, argc, argv_ptr)`, so it gets them as parameters. The
>    program's `main`-equivalent is `TaskCo entry(Task* me, int argc, const
>    char** argv)` — the `argv` is the kernel's `argv_ptr` array.)

Next: [Chapter 13 — wait & signals](ch13-wait-and-signals.html).
