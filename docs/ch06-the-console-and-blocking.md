# Chapter 6 — The console & blocking

Chapter 5 built the trap: a program can now *ask* the kernel for things. But
it can only ask for `getpid` and the like. This chapter gives it something
to actually do — **talk to a terminal** — and in doing so it builds the two
biggest ideas in the whole OS:

- the **VFS**: a `File` is not a device, a disk, or a network — it is a
  *pointer to a vtable* that says how to read, write, and close *this*
  open file;
- **blocking**: a `read` on an empty console is not "return an error" — it
  is "sleep until a key arrives, then return the keys."

The console is the perfect first device, because it is the one you are
looking at. When you type `echo hi` and see `hi`, you will have *watched*
the entire I/O machinery of this OS do its job.

## A `File` is a vtable

The VFS is in `src/fs.h`. The central object is `File` — an *open file
description* — and it is small on purpose:

```cpp
struct File {
    // vtable: read returns bytes read, or FILE_BLOCK (-1000) to block the caller
    struct VOps {
        s64 (*read)(File*, Task*, u8*, u32);
        s64 (*write)(File*, Task*, const u8*, u32);
        s64 (*lseek)(File*, s64, int);
        void (*close)(File*);
    };
    static constexpr s64 FILE_BLOCK = -1000;

    const VOps* vops;
    void* fs;         // UnixFs* for filesystem files
    void* dev;        // Device* for device files
    Inode* ino;       // filesystem files
    u32 off = 0;
    int flags = O_RDONLY;
    int refcnt = 0;
    u32 extra = 0;    // driver-private (pipes: 0 = read end, 1 = write end)
};
```

A `File` is what a file-descriptor slot points at (Chapter 3: `Task::fd[i]`).
It has:

- **`vops`** — *how* this file is read/written/closed. Four function
  pointers. That is the whole VFS: the kernel never knows *what* a file is;
  it calls `f->vops->read(f, t, buf, n)` and the vop decides. A disk file's
  vop reads from the filesystem; the console's vop reads from an input ring;
  a socket's vop reads from the network stack (Chapter 20). The `read(2)`
  syscall (Chapter 5) is *identical* for all of them.
- **`fs` / `ino`** — for filesystem files: which filesystem and which inode.
- **`dev`** — for device files: which driver (the `Device*`).
- **`off`** — the *file offset*. This is the state that makes a file a
  file: two processes can `open` the same file and get two `File` objects
  with independent `off`s (or, via `dup`/fork, share one — Chapter 11).
- **`flags`** — the open flags that matter at I/O time: `O_RDWR` (can I
  write?) and `O_APPEND` (every write goes to the end). Remember
  `O_APPEND = 0x400` — it will matter in the "pitfall we hit" below.
- **`refcnt`** — how many `File` pointers exist (fd slots, plus any
  children that inherited it via fork). `close` decrements; the object dies
  at zero. (This is why `init->fd[1] = init->fd[2] = c1; c1->refcnt = 2;`
  at boot, Chapter 4.)

`FILE_BLOCK` is the vop's way of saying "I can't do this *now*": the vop
returns `-1000` *instead of a count or errno*, and the syscall layer
(Chapter 5) turns that into `SC_BLOCKED` and parks the task. The vop set up
the parking before returning (`t->blk_file = f`, `t->state =
TASK_BLOCKED`), and `wake_task` (Chapter 5) will later *re-run this exact
vop* when the resource is ready. That re-run is the contract: **a vop must
be idempotent in the sense that calling it again, now that data exists,
succeeds.**

The `Device` interface is the other half — a driver is a vop *provider*:

```cpp
struct Device {
    u32 dev_id;
    virtual ~Device() = default;
    virtual s64 read(File* f, Task* t, u8* buf, u32 n) { ...; return -E_IO; }
    virtual s64 write(File* f, Task* t, const u8* buf, u32 n) { ...; return (s64)n; }
    virtual void close(File* f) { ...; }
};
```

And device files get a *generic* `File::VOps` that just forwards to the
`Device`'s virtuals:

```cpp
static s64 dev_read_vop(File* f, Task* t, u8* buf, u32 n) {
    return ((Device*)f->dev)->read(f, t, buf, n);
}
static s64 dev_write_vop(File* f, Task* t, const u8* buf, u32 n) {
    return ((Device*)f->dev)->write(f, t, buf, n);
}
// ...
const File::VOps DEV_VOPS = { dev_read_vop, dev_write_vop, dev_lseek_vop, dev_close_vop };
```

So the layers are: **syscall → `File::vops` → `Device` virtual → driver.**
Adding a new device is: write a `Device` subclass, register it, and `mkdev`
a `/dev/...` inode. Nothing in the syscall layer changes. (The filesystem's
vops, `FS_VOPS`, are analogous — Chapter 14.)

> **Design decision. The VFS is a *vtable*, not a *hierarchy* of C++
> classes the kernel knows about.** The kernel's `sc_read`/`sc_write` never
> mention "console," "pipe," "disk," or "socket" — only `f->vops->read`.
> The alternative — `switch (f->kind) { case CONSOLE: ... case DISK: ... }`
> — would mean every new I/O type touches the syscall layer. The vtable
> inverts it: the *device* plugs into the kernel, not the other way
> around. (It is the same idea as the `SOCK_VOPS` in Chapter 20, which
> makes sockets *files* — `read(fd)` on a socket works because the socket's
> `File` has socket vops.)

## The console: an input ring + a TTY

The console is `ConsoleDev`, a `Device` in `kernel.h` / `fs.cpp`:

```cpp
struct ConsoleDev : Device {
    ConsoleDev() { dev_id = 1; }
    Kernel* k = nullptr;
    std::deque<u8> in;       // the input ring: typed-but-unread bytes
    bool eof = false;
    Task* rd_wait = nullptr; // the task blocked in read (if any)

    s64 read(File* f, Task* t, u8* buf, u32 n) override;
    s64 write(File* f, Task* t, const u8* buf, u32 n) override;
    void close(File* f) override;

    void key(const std::string& bytes);      // from the keyboard driver
    void mark_eof();
};
```

`in` is the **input ring**: every key the keyboard driver feeds (Chapter 4:
`on_key` → `console.key(bytes)`) is pushed here, in order. A `read` pops
from it. It is a `std::deque<u8>` — a few kilobytes at most — and it is the
whole "terminal buffer" of this OS.

`read` is the money shot — it is *the* blocking read:

```cpp
s64 ConsoleDev::read(File* f, Task* t, u8* buf, u32 n) {
    if (in.empty()) {
        if (eof) return 0;
        rd_wait = t;
        t->blk_file = f;              // so wake_task can re-run this read
        t->state = TASK_BLOCKED;
        t->block_reason = BLK_CONSOLE;
        t->block_key = (u64)this;
        return File::FILE_BLOCK;
    }
    u32 cnt = n;
    while (cnt && !in.empty()) { *buf++ = in.front(); in.pop_front(); cnt--; }
    return (s64)(n - cnt);
}
```

Two branches, and the branching *is* the design:

- **There is data.** Pop up to `n` bytes into the kernel buffer, return the
  count. The task keeps running (the syscall returns a count, not
  `FILE_BLOCK`), and its next `read` gets the next bytes.
- **There is no data and no EOF.** *Park the task.* Set `rd_wait = t` (so a
  future key knows who to wake), stamp the blocking fields on the task
  (`blk_file`, `state`, `block_reason`, `block_key`), and return
  `FILE_BLOCK`. The task's `co_await os::read(...)` will suspend, and *no
  more of the task's code runs until a key arrives or a signal comes.*

Now the other side — what happens when you type a key. `on_key` (Chapter 4)
echoes the byte to the sink and then calls `console.key(bytes)`:

```cpp
void ConsoleDev::key(const std::string& bytes) {
    for (char c : bytes) in.push_back((u8)c);
    if (rd_wait && rd_wait->state == TASK_BLOCKED) {
        rd_wait->k->wake_task(rd_wait);   // re-runs the blocked read
        rd_wait = nullptr;
    }
}
```

The key goes into the ring; and if a task is *blocked* waiting for input,
the console **wakes it** — `wake_task` (Chapter 5) re-runs the console's
`read` vop, which now sees a non-empty `in`, copies the bytes into the
*original* user buffer, stores the count in `t->pending`, and puts the task
on the ready queue. When the task's coroutine resumes, its
`co_await os::read(...)` evaluates to the byte count, and the character
just typed is in its buffer.

> **Run it.** This is the moment the OS becomes a *terminal*. Boot it:
>
> ```bat
> build\Release\mini-os.exe
> ```
> ```
> [ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.
> mini-os:/$
> ```
>
> The `mini-os:/$` prompt is the shell (`/bin/sh`, pid 1) — and right after
> printing it, the shell is *blocked in `read_line`*, which is a
> `co_await os::read(0, ...)` on an empty console. Type a character. Watch:
> the kernel echoes it (Chapter 4), the console's `key()` pushes it into
> `in`, sees `rd_wait` is the shell, and wakes it; the shell's `read`
> re-runs, returns 1 byte, and the shell's `read_line` loop continues until
> it sees `\n`. Type `help` and Enter. You have just *driven the blocking
> I/O path with your fingers.*
>
> ```
> mini-os:/$ help
> mini-os commands:
>   echo, cat, ls, cd, pwd, mkdir, mv, rm, rmdir
>   sh [script], sleep N, kill PID, nice P N, jobs, ps, meminfo
>   uname, date, ping IP, udpecho, netstat, httpd PORT, wget URL
>   exit
> mini-os:/$
> ```

`write` is the trivial branch of the console — the TTY's output side:

```cpp
s64 ConsoleDev::write(File*, Task*, const u8* buf, u32 n) {
    if (k) k->kprint(std::string((const char*)buf, n));
    return (s64)n;
}
```

A console write is "print these bytes." (The `kprint` here is the *sink*
write — `MemSink` in tests, `HostSink` interactively — so a program's
`write(1, ...)` and the kernel's own `kprint` land in the same place, in
the same order. That is why a test that asserts on the console output sees
the program's output *interleaved* with the kernel's, exactly as on a real
terminal.)

`/dev/null` is the other registered device — the canonical "a file that
eats everything," and the first taste of a device with no state:

```cpp
struct NullDevice : Device {
    NullDevice() { dev_id = 2; }
    s64 read(File*, Task*, u8*, u32) override { return 0; }      // always EOF
    s64 write(File*, Task*, const u8*, u32 n) override { return (s64)n; }
};
static NullDevice g_nulldev;

Device* Kernel::device(u32 id) {
    switch (id) {
        case 1: return &console;
        case 2: return &g_nulldev;
        default: return nullptr;
    }
}
```

`read` from `/dev/null` is always 0 (EOF); `write` to it always "succeeds."
It is the OS's first *useless* file, and it is the one you will reach for
most (any program that wants to discard output).

## The file-descriptor table: `open_dev` and friends

A device is *usable* only once it is in a task's fd table. At boot, the
kernel opens the console *as a `File`* and wires it into the init task
(Chapter 4). The opening machinery (in `syscall.cpp`) is the same for
devices and files — `open_dev` for devices, `sc_open` for paths:

```cpp
File* Kernel::open_dev(u32 dev_id, int flags) {
    Device* d = device(dev_id);
    if (!d) return nullptr;
    u8* p = kheap.alloc(sizeof(File));
    if (!p) return nullptr;
    File* f = (File*)p;
    f->vops = &DEV_VOPS;
    f->dev = d;
    f->flags = flags;
    f->refcnt = 1;
    f->off = 0;
    return f;
}
```

`open_dev` allocates a `File` in the kernel heap, points its vops at
`DEV_VOPS`, and sets `refcnt = 1`. Every subsequent `open` of a device
inode (Chapter 15: the `/dev/console` inode) does the same, via `sc_open`.
A task's `fd` slot then points at this `File`. That is why `init`'s three
standard streams are two `File` objects (Chapter 4): fd 0 and fd 1/2 each
point at a *separate* `File` with its own `off` and `refcnt` — the console
driver is shared, but the *open descriptions* are not.

## The userland "libc": `u.h`

Now the other half of the console: *reading a line*. A real shell reads
character-by-character until a newline, so it doesn't swallow the next
line. In this OS, that logic lives in the userland "libc" — `src/u.h` —
which is a set of **helper coroutines** built on the raw `os::` syscalls.
This is the first place you see the helper mechanism (the `TaskCo`
awaitable, Chapter 5) in action, so we will go slow.

The foundation is a **scratch buffer** in the task's *own* address space.
Remember (Chapter 5): user code talks to the kernel in *virtual
addresses*, not host pointers. So a user function that needs to "put a
string where the kernel can read it" must first map memory in the task's
heap and copy into it. `u::scratch` does that, once, per task, and caches
the result in the PCB (`scratch_va`, `scratch_len`, Chapter 3):

```cpp
// A per-task user-space scratch buffer (brk region), cached in the PCB so
// repeated calls reuse the allocation. Grows (re-maps) when a bigger one is
// requested. Returns the VA, or 0 on OOM.
inline TaskCo scratch(Task* me, u32 min_len) {
    u32 want = (min_len + PAGE - 1) / PAGE * PAGE;
    if (want < PAGE) want = PAGE;
    if (me->scratch_len < want) {
        if (me->scratch_va) {
            co_await os::munmap(me, me->scratch_va, me->scratch_len);
            me->scratch_va = 0;
            me->scratch_len = 0;
        }
        SResult r = co_await os::mmap(me, want);
        if (r.i < 0) co_return SResult{0, nullptr};
        me->scratch_va = (u32)r.i;
        me->scratch_len = want;
    }
    co_return SResult{(s64)me->scratch_va, nullptr};
}
```

Note: `scratch` is a **coroutine** (it `co_await`s `mmap`/`munmap`), and it
`co_return`s an `SResult` holding the *virtual address* of the buffer. A
program uses it like any helper:

```cpp
SResult sv = co_await u::scratch(me, 256);   // sv.i = VA of a 256-byte user buffer
```

Now `read_line` — the function the shell blocks in. It reads **one byte at
a time** (deliberately; see the comment) until a newline or EOF, NUL-
terminates in the scratch buffer, and returns the line length:

```cpp
// Read one line from fd into the scratch buffer (at VA 0, NUL-terminated,
// newline stripped). Returns >0 = line length, 0 = EOF, -errno (e.g. -E_INTR
// when a signal interrupted the blocking read). The data is valid until the
// next u:: helper that uses the scratch buffer: copy it out with copyout.
//
// Reads ONE BYTE AT A TIME so it never consumes past the first newline: the
// console (and any fd) may hold several lines at once, and a chunked read
// would swallow the extra lines. (Bulk reads use read_all instead.)
inline TaskCo read_line(Task* me, int fd, u32 cap) {
    if (cap < 2) cap = 256;
    SResult sv = co_await scratch(me, cap);
    if (sv.i == 0) co_return SResult{-(s64)E_NOMEM, nullptr};
    u32 va = (u32)sv.i;
    u32 off = 0;                    // bytes of the line so far
    u8 nul = 0;
    for (;;) {
        if (off + 1 >= cap) break;              // keep room for the NUL
        SResult r = co_await os::read(me, fd, va + off, 1);
        if (r.i < 0) co_return SResult{r.i, nullptr};
        if (r.i == 0) break;                   // EOF
        char c = 0;
        co_await os::copyout(me, va + off, 1, (s64)&c);
        if (c == '\n' || c == '\r') break;     // end of line (dropped)
        off++;
    }
    co_await os::copyin(me, (s64)&nul, 1, va + off);    // NUL-terminate
    co_return SResult{(s64)off, (u8*)(uintptr_t)va};    // 0 = EOF
}
```

Trace it against the console: the shell calls `co_await u::read_line(me, 0,
256)`. `read_line` is a coroutine, so `co_await`-ing it parks the shell and
hands `read_line`'s frame to the kernel as the task's `drive` (Chapter 4,
step 6, outcome 2). The kernel then resumes `read_line`, which `co_await`s
`os::read(me, 0, va, 1)` — *a syscall*. The console is empty, so the
console's `read` vop parks the *task* (`rd_wait = t`, `FILE_BLOCK`), the
run loop parks the task, and **both** the shell's frame and the
`read_line` frame are suspended, with `drive` pointing at `read_line`. When
a key arrives, the console wakes the task; the kernel re-runs the console
read, which now returns 1 byte; the task resumes *inside* `read_line`'s
`for(;;)`; `read_line` copies the byte out, sees it isn't `\n`, loops, and
`co_await`s `os::read` again. It keeps doing this one byte at a time until
a newline. When it sees `\n`, it NUL-terminates and `co_return`s the
length. The kernel (Chapter 4, step 6, outcome 3) sees the helper completed,
destroys `read_line`'s frame, stashes its `SResult` in `t->helper_result`,
and resumes the *shell*, whose `co_await u::read_line(...)` evaluates to the
line length, and whose scratch buffer now holds the command (NUL-terminated,
newline stripped).

This is the **helper mechanism** in full, and it is the same pattern the
whole userland uses: *user functions are coroutines that issue syscalls,
and a program `co_await`s them.* The kernel drives them because it is the
only driver (Chapter 1). The `parent` link (Chapter 5) is what lets the
kernel, when a helper finishes, find the program that asked for it and hand
it the result.

> **Design decision. `read_line` reads one byte at a time.** This looks
> wasteful — 10 syscalls for a 10-char line instead of 1. It is
> *deliberate*, and the reason is a subtle one: a `read` on a console (or
> pipe, or socket) may return *more* than you asked for, up to `n` bytes.
> If `read_line` did `read(fd, buf, 255)` and the console held `help\nls\n`
> (the user typed two commands fast), a 255-byte read would swallow *both*
> lines, and the shell would execute `help` and then have `ls` "missing" —
> it would read the next line and find `ls` had already been consumed into
> the first read's buffer. Reading one byte at a time means a `read` of 1
> byte returns *exactly* 1 byte, and the loop stops at the first `\n`
> without eating what follows. The cost is one syscall per byte; the
> benefit is *correct line framing.* (The bulk path, `read_all`, is used
> where you *want* to swallow everything — `cat`, `wget` — where there is
> no "next line" to protect.)

The rest of `u.h` is the same pattern applied to the everyday needs of a
program, and you will see them all over `programs.cpp` (Chapter 22):

- `u::strva(me, s)` — copy a host string into the scratch buffer, return
  its VA. This is how a program passes a *string argument* to the kernel
  (e.g. the path to `open`): user code can't hand a `std::string`'s pointer
  to the kernel, only a VA into its own heap.
- `u::openf(me, path, flags)` — `strva` + `os::open`. The workhorse "open a
  file by name."
- `u::wfd(me, fd, s)` / `u::w(me, s)` — write a string to a fd (fd 1 =
  stdout), in a loop until all bytes are written. This is what `echo` is
  built from.
- `u::puts(me, s)` — `w` + `"\n"`.
- `u::file_read(me, path, out)` — open + `read_all` + close, into a host
  `std::string`. This is what `cat` is.
- `u::file_write(me, path, data, len)` — open (create/truncate) + write
  loop + close.

Every one of them is a coroutine that `co_await`s raw `os::` syscalls, and
every one stages its data in the task's scratch buffer *through the MMU*.
That last detail is not cosmetic: it means the "user" code in this OS is
*memory-isolated from the kernel* in the same way a real process is — it
cannot pass a host pointer in; it can only hand a VA, and the kernel copies
across the boundary via `cp_from_user`/`cp_to_user` (Chapter 5). The
*boundary* is real; only the *hardware* is simulated.

## The `open` path for devices: `sc_open`

The full `open` syscall handles three cases (device, file, and the
`pick_fs` routing between rootfs and tmpfs). The device branch, which is
what `/dev/console` uses, is:

```cpp
SResult Kernel::sc_open(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    std::string path = user_cstr(this, t, (va_t)a0, (u32)a1);
    int flags = (int)a2;
    if (path.empty()) return SResult{-(s64)E_NOENT, nullptr};

    std::string fs_path;
    UnixFs* fs = pick_fs(this, t, path, fs_path);
    Inode* ino = nullptr;
    int r = fs->open_file(t->cwd, fs_path.c_str(), flags, &ino);
    if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos

    // directories open read-only only (O_WRONLY is the write bit in O_WRONLY|O_RDWR)
    if (ino->type == 2 && (flags & O_WRONLY))
        return SResult{-(s64)E_ISDIR, nullptr};

    File* f;
    if (ino->type == 3) {                     // character device
        Device* d = device(ino->dev);
        if (!d) return SResult{-(s64)E_NOENT, nullptr};
        u8* p = kheap.alloc(sizeof(File));
        if (!p) return SResult{-(s64)E_NOMEM, nullptr};
        f = (File*)p;
        f->vops = &DEV_VOPS;
        f->dev = d;
        f->flags = flags & (O_RDWR | O_APPEND);
        f->refcnt = 1;
        f->off = 0;
    } else {
        // regular file: FS_VOPS, ino, flags...
        // (Chapter 14)
    }
    int fd = alloc_fd(t);
    if (fd < 0) { /* release f, return -ENOSPC-equivalent */ }
    t->fd[fd] = f;
    return SResult{fd, nullptr};
}
```

Two things worth the full attention:

- **`pick_fs`** routes the path: `/tmp/...` goes to the RAM `tmpfs`,
  everything else to the disk `rootfs` (Chapter 15). A relative path goes
  to whichever filesystem the task's `cwd` lives in (`cwd_in_tmp`). This is
  the "mount" — not a real mount table, but the same *effect*: two
  filesystems, one namespace, decided per-path.
- **`f->flags = flags & (O_RDWR | O_APPEND)`** — *this line is where a real
  bug lived*, and it is the chapter's pitfall.

> **Pitfall we hit — the `O_APPEND` mask.** `O_APPEND` is `0x400`. The first
> version of the device branch did `f->flags = flags & 0xFF` — "keep the low
> byte of the flags." That masked `O_RDWR` (0x3) fine, but it *zeroed*
> `O_APPEND` (0x400), because 0x400 is not in the low byte. Result: a file
> opened with `O_APPEND` behaved as if it were opened without it — every
> `write` went to the *current offset* (0, for a fresh file), so `echo a >>
> file` followed by `echo b >> file` produced `b` (the second write
> overwrote the first at offset 0) instead of `a\nb\n`.
>
> The symptom was a *test*: `fs_shell_append_redirect` ran `echo first >>
> /tmp/x` then `echo second >> /tmp/x` and `cat`'d the file, expecting
> `first\nsecond\n`. It got `second\n` — a single line. The forensics: the
> redirect parser (Chapter 16) was passing `O_APPEND` correctly; `open` was
> dropping it. One `& 0xFF` in the wrong place, and the append semantics
> vanished. The fix: mask for *the flags that matter at I/O time*, not "the
> low byte": `f->flags = flags & (O_RDWR | O_APPEND)`. `O_CREAT`/`O_TRUNC`
> are *open-time* flags (handled by the filesystem before the `File`
> exists); `O_RDWR`/`O_APPEND` are *I/O-time* flags (the `File` must keep
> them for every subsequent `write`/`lseek`). The bug was a confusion of
> the two categories, encoded as a mask that happened to clip `O_APPEND`.
>
> The lesson, and the reason this is in the book: **a mask is a policy.**
> `& 0xFF` is not "keep the flags" — it is "keep the low byte," and the low
> byte is not the set of flags you care about. When you write a mask, write
> the *named* bits you mean to keep, or you will clip the one you don't.

## What you can do now

The OS now has: a kernel that boots and loops (Ch. 4), a trap (Ch. 5), a
console you can type into, and a userland that can read a line and print a
string. That is enough for the shell to exist — and it does, because the
*next* chapters build it. But before we do, a quick inventory of what
"blocking" has bought us, because the rest of the I/O chapters (pipes,
sockets) are *exactly* this pattern:

- A `read` on empty input **blocks** (vop returns `FILE_BLOCK`, task
  parks), and is **woken** when data arrives (device calls `wake_task`,
  which re-runs the vop and delivers the count).
- The task's `co_await` resumes with the *real* result — it never re-issues
  the read.
- A **signal** to a blocked task wakes it with `-EINTR` (Chapter 4, step 4),
  so `Ctrl+C` can interrupt a `cat` that is sitting in a blocking read.
- The *device* owns the "who is waiting" (`rd_wait`); the *task* owns the
  "what was I doing" (`blk_file`, `blk_buf`, `blk_n`). `clear_waiters`
  (Chapter 13) reconciles them when a task dies.

> **Your move.**
> 1. Trace, byte by byte, what happens when you type `hi` and Enter into an
>    empty console, from `on_key` to the shell's `read_line` returning 2.
>    (Where is the byte when the shell is blocked? In `ConsoleDev::in`.
>    Who moves it? `wake_task` re-running `ConsoleDev::read`.)
> 2. What happens if *two* tasks are both blocked in `read` on the console
>    (impossible today, because there is one `rd_wait` — but reason about
>    it)? What would `rd_wait` have to become? (A *list* of waiters, and a
>    fair wake — this is exactly what a pipe's `rd_wait` becomes when you
>    add `select`/multiple readers. We keep the console single-reader on
>    purpose: the shell is the only reader of `/dev/console`.)
> 3. Add a `u::` helper `count_char(me, fd, char c)` that reads a whole
>    stream and returns how many times `c` appears (use `read_all` and
>    count). Then write a tiny program that `co_await`s it on a file. This
>    is your first *user program built from the libc* — Chapter 22 is
>    "write your own program," but this is the warm-up.

Next: [Chapter 7 — Physical memory](ch07-physical-memory.html).
