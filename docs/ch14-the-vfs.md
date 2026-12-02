# Chapter 14 — The VFS

Chapter 6 met the VFS through the console — one device, one vtable. This
chapter is the *complete* VFS: the idea that **a file descriptor is just a
pointer to a vtable**, and that *disk files*, *devices*, and *pipes* are all
"files" in the same sense — same `read`/`write`/`lseek`/`close`, same fd
table, same `dup2` — differing only in *which vops* the `File` points at.
And it builds the **pipe**, the primitive the shell's pipelines (Chapter 16)
are made of.

## The four vtables

There are *four* `File::VOps` in the OS, and they exhaust the "what can you
`read`/`write`?" question:

```cpp
// fs.cpp
static s64 fs_read_vop(File* f, Task* t, u8* buf, u32 n) {
    (void)t;
    UnixFs* fs = (UnixFs*)f->fs;
    s64 r = fs->read_data(f->ino, f->off, buf, n);
    if (r > 0) f->off += (u32)r;
    return r;
}
static s64 fs_write_vop(File* f, Task*, const u8* buf, u32 n) {
    if (!(f->flags & O_WRONLY) && !(f->flags & O_RDWR)) return -E_ACCES;
    UnixFs* fs = (UnixFs*)f->fs;
    if (f->flags & O_APPEND) f->off = f->ino->size;
    s64 r = fs->write_data(f->ino, f->off, buf, n);
    if (r > 0) f->off += (u32)r;
    return r;
}
static s64 fs_lseek_vop(File* f, s64 off, int whence) {
    u32 base = (whence == 0) ? 0 : (whence == 1) ? f->off : f->ino->size;
    s64 n = (s64)base + off;
    if (n < 0) return -E_ACCES;
    f->off = (u32)n;
    return (s64)f->off;
}
const File::VOps FS_VOPS = { fs_read_vop, fs_write_vop, fs_lseek_vop, nullptr };
```

`FS_VOPS` is the *disk/ram file* vtable — it reads/writes through the
*filesystem* (`f->fs`, a `UnixFs*`) at the file's *inode* (`f->ino`) and
*offset* (`f->off`). Note the three behaviors that make a "file" a file:

- **`f->off` advances** after a read/write (the "current position" of the
  open description). Two `File`s on the same inode (two separate `open`s)
  have *independent* `off`s; a `fork`'d child *shares* the parent's `File`
  (and its `off`, Chapter 11).
- **`O_APPEND`** — `fs_write_vop` re-sets `f->off = f->ino->size` *before*
  every write. That is the *entire* append semantics: "a write to an
  `O_APPEND` file always goes to the end." (Remember `O_APPEND = 0x400` —
  Chapter 6's pitfall was the `open` that *masked it away*.)
- **`lseek`** — `fs_lseek_vop` sets `f->off` to `base + off` where `base` is
  0 (SEEK_SET), `f->off` (SEEK_CUR), or the file size (SEEK_END). A *seek*
  is just "move the offset"; the next read/write uses it.

`DEV_VOPS` (Chapter 6) is the *device* vtable — it forwards to a `Device*`'s
virtual `read`/`write`/`close` (`f->dev`). The console, `/dev/null`, and —
as we're about to see — *pipes* all use `DEV_VOPS`.

`SOCK_VOPS` (Chapter 20) is the *network socket* vtable — it forwards to the
network stack's `do_recv`/`do_send`/`close`. (A socket is a "file" too:
`read(fd)` on a TCP socket works because the socket's `File` has
`SOCK_VOPS`.)

So: **disk → `FS_VOPS`; device/pipe → `DEV_VOPS`; socket → `SOCK_VOPS`.**
The `File`'s `vops` pointer is the *only* thing that tells the syscall layer
how to read/write it. The `sc_read`/`sc_write` (Chapter 5) are *identical*
for a disk file, the console, a pipe, and a socket — they just call
`f->vops->read(f, t, buf, n)`. *That* is "everything is a file."

> **Design decision. A pipe is a `Device` (uses `DEV_VOPS`), not its own
> vtable.** A pipe has *two* ends (a read-end and a write-end) that are the
> *same* underlying buffer but with *different* allowed operations. The
> cleanest way to model that is: a `PipeDev` (a `Device` subclass) with a
> *single* buffer and two "waiters" (`rd_wait`, `wr_wait`), and *two*
> `File`s pointing at it — one with `extra = 0` (read-end) and one with
> `extra = 1` (write-end). The `File::extra` field (Chapter 6) is the
> "which end am I" discriminator; the `PipeDev::close` vop reads `f->extra`
> to know which end closed. This keeps the pipe *inside* the `Device`
> abstraction (one vtable, `DEV_VOPS`) rather than inventing a fifth
> vtable. The cost is that `extra` is a *driver-private* field (only the
> pipe uses it); the benefit is that the pipe is "just a device with two
> open descriptions," which is exactly what a pipe *is.*

## The pipe: `PipeDev`

A pipe is a *buffered, blocking, one-way* channel between two (or more)
processes. It is the shell's `|` primitive: `cat file | grep x` means "cat
writes to a pipe's write-end; grep reads from the same pipe's read-end."
The `PipeDev` (`kernel.h`/`fs.cpp`):

```cpp
struct PipeDev : Device {
    PipeDev() { dev_id = 0; }
    std::vector<u8> buf;             // the pipe's content
    static constexpr u32 CAP = 64 * 1024;  // 64 KB capacity
    Task* rd_wait = nullptr;         // a task blocked in read (if any)
    Task* wr_wait = nullptr;         // a task blocked in write (if any)
    bool rd_closed = false;          // the read-end has been closed
    bool wr_closed = false;          // the write-end has been closed

    s64 read(File* f, Task* t, u8* buf, u32 n) override;
    s64 write(File* f, Task* t, const u8* buf, u32 n) override;
    void close(File* f) override;    // f->extra: 0 = read end, 1 = write end
};
```

The *buffer* is a `std::vector<u8>` of up to 64 KB. The two *waiters* are
the "who is blocked on me" pointers (one reader, one writer — we keep a
pipe *single-reader, single-writer* at a time; a pipe with multiple readers
is a different, more complex object we don't build). The two *closed* flags
are the "is this end dead" state.

`read` is the *blocking read*:

```cpp
s64 PipeDev::read(File* f, Task* t, u8* dst, u32 n) {
    if (wr_closed && buf.empty()) return 0;                    // EOF
    if (buf.empty()) {
        rd_wait = t;
        t->blk_file = f;              // so wake_task can re-run this read
        t->state = TASK_BLOCKED;
        t->block_reason = BLK_PIPE_RD;
        t->block_key = (u64)this;
        return File::FILE_BLOCK;
    }
    u32 cnt = std::min(n, (u32)buf.size());
    memcpy(dst, buf.data(), cnt);
    buf.erase(buf.begin(), buf.begin() + cnt);
    if (wr_wait && wr_wait->state == TASK_BLOCKED) {
        wr_wait->k->wake_task(wr_wait);   // space freed: writer re-runs
        wr_wait = nullptr;
    }
    return (s64)cnt;
}
```

- **EOF.** If the *write-end is closed* and the buffer is *empty*, `read`
  returns 0 (EOF). This is the "the writer is done and there's nothing left"
  condition — the *whole* "a pipeline terminates" idea. (`wr_closed` is set
  when the write-end's last reference is closed, below.)
- **Block.** If the buffer is *empty* (and the writer isn't done), *park*
  the reader (`rd_wait = t`, `FILE_BLOCK`). (Same as the console's blocking
  read, Chapter 6.)
- **Read.** Copy `min(n, buf.size())` bytes out, *erase them from the front*
  of the buffer. Then — *crucially* — **wake a blocked writer**, if any:
  reading *freed space*, so a writer that was blocked on "the pipe is full"
  can now write. (The `wake_task` re-runs the writer's write vop, Chapter 5.)

`write` is the *blocking write*:

```cpp
s64 PipeDev::write(File* f, Task* t, const u8* data, u32 n) {
    if (wr_closed) return 0;
    if (rd_closed) {
        t->pending_sig.push_back(SIGPIPE);
        return -E_PIPE;
    }
    if (buf.size() + n > CAP) {
        wr_wait = t;
        t->blk_file = f;              // so wake_task can re-run this write
        t->state = TASK_BLOCKED;
        t->block_reason = BLK_PIPE_WR;
        t->block_key = (u64)this;
        return File::FILE_BLOCK;
    }
    buf.insert(buf.end(), data, data + n);
    if (rd_wait && rd_wait->state == TASK_BLOCKED) {
        rd_wait->k->wake_task(rd_wait);
        rd_wait = nullptr;
    }
    return (s64)n;
}
```

- **Write-end closed.** Return 0 (a write to a closed write-end is a no-op).
- **Read-end closed.** The reader is *gone*; a write to a pipe with no
  reader is **`SIGPIPE`** (the "broken pipe" signal) and `-E_PIPE`. This is
  the classic "you wrote to a pipe whose reader quit" case — `ls | head`
  (where `head` reads only a few lines and quits) sends `SIGPIPE` to `ls`
  (which is still writing). *This is why `ls | head` doesn't hang* — `ls`
  gets `SIGPIPE` and dies (the default action for `SIGPIPE` is terminate).
- **Full.** If the write would *exceed* the 64 KB capacity, *block* the
  writer (`wr_wait = t`, `FILE_BLOCK`). (The writer parks until the reader
  drains enough, then is woken, above.)
- **Write.** Append to the buffer. Then **wake a blocked reader**, if any
  (data arrived).

`close` is the *end-lifecycle* — and it is the subtle one:

```cpp
void PipeDev::close(File* f) {
    // The vop runs on EVERY close of a reference; the end only "dies" when
    // this is the last reference (sc_close decrements refcnt right after).
    if (f->refcnt != 1) return;
    if (f->extra == 0) {
        rd_closed = true;
        if (wr_wait && wr_wait->state == TASK_BLOCKED) {
            wr_wait->k->wake_task(wr_wait);   // writer re-runs: gets E_PIPE
            wr_wait = nullptr;
        }
    } else {
        wr_closed = true;
        if (rd_wait && rd_wait->state == TASK_BLOCKED) {
            rd_wait->k->wake_task(rd_wait);   // reader re-runs: drains/EOF
            rd_wait = nullptr;
        }
    }
}
```

A `File` is *refcounted* (Chapter 6) — a pipe's read-end `File` may be
held by *multiple* tasks (the shell opened it, and a `fork`'d child
inherited it). So `close` is called *once per reference*, and the end only
"dies" when the *last* reference is closed (`f->refcnt == 1` *before*
`sc_close` decrements it). The *order* is: the vop runs *first* (sees
`refcnt == 1`, sets the closed flag, wakes the other end), *then*
`sc_close` decrements the refcount (to 0) and releases the `File`. (If the
refcount were >1, the vop returns early — *this* reference is closing, but
*other* references still hold the end, so the end isn't dead yet.)

- **Read-end closed** (`extra == 0`): set `rd_closed`; *wake a blocked
  writer* (it re-runs its write, sees `rd_closed`, and gets `SIGPIPE`/
  `-E_PIPE`).
- **Write-end closed** (`extra == 1`): set `wr_closed`; *wake a blocked
  reader* (it re-runs its read, drains the buffer, and gets EOF).

> **Pitfall we hit — the `refcnt != 1` guard in `PipeDev::close`.** The
> first `close` did *not* have the `if (f->refcnt != 1) return;` guard. It
> set `wr_closed = true` on *every* close of *any* reference to the write-
> end. But the shell *opens* the pipe write-end, *forks* (the child
> inherits it), and then *closes its own copy* (Chapter 11's "close fds
> 3.."). The shell's close of *its* reference (refcount was 2: shell +
> child) would set `wr_closed = true` *while the child still held the
> write-end* — so the child's write would see `wr_closed` and return 0
> (a "closed" pipe), and the pipeline produced *no output*. The fix: the
> end only "dies" on the *last* reference (`refcnt == 1`). **A refcounted
> close must check "am I the last reference" before acting** — otherwise an
> intermediate close (the shell dropping its copy) prematurely kills the
> end. (This is the same "refcount is the ownership count" idea as the
> `File` release-at-zero, Chapter 6.)

## The `pipe` syscall

`sc_pipe` creates a pipe and returns the *two* fds (read-end, write-end) to
user memory:

```cpp
SResult Kernel::sc_pipe(Task* t, s64 a0, s64, s64, s64) {
    va_t va = (va_t)a0;
    u32* u = (u32*)mmu_touch(t, va, 8, true);
    if (!u) return SResult{-(s64)E_NOMEM, nullptr};
    PipeDev* p = make_pipe();
    int fds[2];
    for (int i = 0; i < 2; i++) {
        u8* pf = kheap.alloc(sizeof(File));
        int fd = alloc_fd(t);
        if (!pf || fd < 0) {
            if (pf) kheap.release(pf);
            // cleanup the other end if already created
            if (i == 1 && t->fd[fds[0]]) {
                File* f0 = t->fd[fds[0]];
                t->fd[fds[0]] = nullptr;
                if (f0->vops && f0->vops->close) f0->vops->close(f0);
                if (--f0->refcnt == 0) kheap.release((u8*)f0);
            }
            delete p;
            return SResult{-(s64)(i == 0 ? E_NOMEM : E_BADF), nullptr};
        }
        File* f = (File*)pf;
        f->vops = &DEV_VOPS;
        f->fs = nullptr;
        f->dev = p;
        f->ino = nullptr;
        f->off = 0;
        f->flags = i == 0 ? O_RDONLY : O_WRONLY;
        f->refcnt = 1;
        f->extra = (u32)i;
        fds[i] = fd;
        t->fd[fd] = f;
    }
    u[0] = (u32)fds[0];
    u[1] = (u32)fds[1];
    return SResult{0, nullptr};
}
```

- **`mmu_touch`** — the user gives a VA for a 2-element `int` array (8
  bytes); the kernel writes the two fds *into it* (through the MMU, so the
  user buffer is validated). (This is the "syscall returns a *struct* to
  user memory" pattern — `pipe` is the canonical "returns two ints" syscall.)
- **Two `File`s, one `PipeDev`.** `i == 0` → the *read-end* (`O_RDONLY`,
  `extra = 0`); `i == 1` → the *write-end* (`O_WRONLY`, `extra = 1`). Both
  point at the *same* `PipeDev* p`. That is the "two ends, one buffer"
  model (above).
- **Error cleanup.** If the *second* end's `File` or fd fails, the *first*
  end is *cleaned up* (closed + released) and the `PipeDev` is `delete`d —
  no half-created pipe leaks. (The "if `i == 1`, clean up `fds[0]`" branch.)

`alloc_fd` (Chapter 5) hands out the lowest free fd slot; a process with all
32 slots full gets `-E_BADF` (no fd) from `pipe` — "out of file
descriptors" is a *testable* event (Chapter 2's `MAXFD`).

## The `close` and `lseek` syscalls

`sc_close` is the *uniform* close (works for *any* vtable):

```cpp
SResult Kernel::sc_close(Task* t, s64 a0, s64, s64, s64) {
    int fd = (int)a0;
    if (fd < 0 || fd >= MAXFD) return SResult{-(s64)E_BADF, nullptr};
    File* f = t->fd[fd];
    if (!f) return SResult{-(s64)E_BADF, nullptr};
    t->fd[fd] = nullptr;
    if (f->vops && f->vops->close) f->vops->close(f);
    if (--f->refcnt == 0) kheap.release((u8*)f);
    return SResult{0, nullptr};
}
```

Clear the fd slot, call the vtable's `close` (if any — `FS_VOPS`'s is
`nullptr`, a no-op), decrement the refcount, release the `File` at zero.
*This* is why the pipe's `close` vop checks `refcnt == 1` *before* the
decrement (above) — the decrement happens *right after* the vop.

`sc_lseek` is the *uniform* seek:

```cpp
SResult Kernel::sc_lseek(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    int fd = (int)a0;
    if (fd < 0 || fd >= MAXFD || !t->fd[fd]) return SResult{-(s64)E_BADF, nullptr};
    File* f = t->fd[fd];
    s64 r = (f->vops && f->vops->lseek) ? f->vops->lseek(f, a1, (int)a2) : -E_IO;
    return SResult{r, nullptr};
}
```

Call the vtable's `lseek` (a pipe's `lseek` is `-E_IO` — you can't seek a
pipe; a console's is a no-op returning the offset). *Seeking is a file
concept; pipes and sockets don't seek.*

## "Everything is a file": the payoff

The VFS's *point* is that the *user program* doesn't know what its fd is. A
program does:

```cpp
int fd = co_await u::openf(me, "/tmp/x", O_RDONLY);   // a disk file
int pfd[2]; co_await os::pipe(me, (u32)va);          // a pipe
int sock = co_await os::socket(me, SOCK_STREAM, 80); // a socket
co_await os::read(me, fd, va, n);                    // SAME call, any of them
```

The `read` syscall is *identical* for a disk file, a pipe, and a socket —
it calls `f->vops->read`. The *program* writes one `read` and it works on
*all* of them. That is the "everything is a file" abstraction, and it is
*real* here: the `sc_read`/`sc_write` (Chapter 5) never branch on "is this
a disk, a pipe, or a socket" — they branch on *the vops pointer*. The VFS
is what makes `cat` work on a file *and* `grep` work on a pipe *and*
`wget` work on a socket, with the *same* `read` call.

> **Run it.** Pipes are the shell's `|`. Boot, run a pipeline:
>
> ```
> mini-os:/$ echo hello | cat
> hello
> mini-os:/$ ls / | cat
> bin
> dev
> etc
> tmp
> www
> ```
>
> (`ls / | cat` — `ls` writes the directory listing to a pipe; `cat` reads
> it and writes it to the console. The *pipe* is the handoff. You can also
> see the pipe's *blocking* behavior: `echo a | sleep 200 | cat` — `cat`
> blocks on the (empty) pipe until `echo` writes, then `sleep` finishes,
> then `cat` gets EOF and prints.)

> **Your move.**
> 1. A pipe's write-end is closed (the writer exited). The reader then
>    `read`s. Walk `PipeDev::read`: what does it return, and why? (`wr_closed`
>    is true, `buf` is empty → returns 0 (EOF). The reader's `read` gets 0,
>    which the program treats as "end of data." That is the pipeline
>    terminating.)
> 2. `ls | head` — `head` reads 10 lines and *exits* (closes the read-end).
>    `ls` is still writing. Walk `PipeDev::close` (read-end, `extra == 0`)
>    and `PipeDev::write` (the next `ls` write): what happens to `ls`?
>    (`close` sets `rd_closed` and wakes a blocked writer; `ls`'s next
>    `write` sees `rd_closed`, pushes `SIGPIPE`, and returns `-E_PIPE`. The
>    `SIGPIPE` (default = terminate) kills `ls`. So `ls` dies mid-write —
>    that is *why* `ls | head` doesn't hang and doesn't fill the disk.)
> 3. Why is a pipe *single-reader, single-writer* (one `rd_wait`, one
>    `wr_wait`)? What would you have to change to support *multiple* readers
>    (a `tee`-like fan-out)? (You'd need a *list* of reader waiters and a
>    fair wake (wake *all* readers when data arrives), and the buffer
>    semantics would change (each reader gets a *copy* of the data, or the
>    data is *partitioned*). We keep it single-reader because the shell's
>    pipelines are *point-to-point* (one writer → one reader); a fan-out
>    pipe is a different (more complex) object, and no program in this OS
>    needs it.)

Next: [Chapter 15 — The filesystem](ch15-the-filesystem.html).
