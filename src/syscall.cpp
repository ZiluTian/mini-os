// syscall.cpp - the syscall layer: dispatch switch + every sc_* implementation
// + the socket VFS vtable.
#include "kernel.h"
#include "uio.h"
#include <cstring>
#include <cstdio>
#include <algorithm>

// ===========================================================================
// socket VFS vtable
// ===========================================================================
static s64 sock_read_vop(File* f, Task* t, u8* buf, u32 n) {
    Socket* s = (Socket*)f->dev;
    if (!s->k) return -E_BADF;
    s64 r = s->k->do_recv(t, s, buf, n);
    if (r == File::FILE_BLOCK) t->blk_file = f;   // wake_task re-runs this
    return r;
}
static s64 sock_write_vop(File* f, Task* t, const u8* buf, u32 n) {
    Socket* s = (Socket*)f->dev;
    if (!s->k) return -E_BADF;
    return s->k->do_send(t, s, buf, n);
}
static s64 sock_lseek_vop(File*, s64, int) { return -E_IO; }
static void sock_close_vop(File* f) {
    Socket* s = (Socket*)f->dev;
    if (!s->k) return;
    if (f->refcnt == 1) s->k->net.close_socket(s);  // last close
    else s->closed = true;
}
const File::VOps SOCK_VOPS = { sock_read_vop, sock_write_vop, sock_lseek_vop, sock_close_vop };

// ===========================================================================
// small helpers
// ===========================================================================
int Kernel::alloc_fd(Task* t) {
    for (int i = 0; i < MAXFD; i++)
        if (!t->fd[i]) return i;
    return -1;
}

static Socket* sock_of(Task* t, int fd, SResult* err = nullptr) {
    if (fd < 0 || fd >= MAXFD || !t->fd[fd]) { if (err) *err = SResult{-(s64)E_BADF, nullptr}; return nullptr; }
    File* f = t->fd[fd];
    if (!f->dev || f->vops != &SOCK_VOPS) { if (err) *err = SResult{-(s64)E_BADF, nullptr}; return nullptr; }
    return (Socket*)f->dev;
}

// pick the filesystem that owns `path` and rewrite the path for it.
// /tmp and /tmp/... live in tmpfs (its root inode *is* /tmp).
static UnixFs* pick_fs(Kernel* k, Task* t, const std::string& path, std::string& fs_path) {
    if (!path.empty() && path[0] == '/') {
        if (path == "/tmp" || path.compare(0, 5, "/tmp/") == 0) {
            fs_path = path.substr(4);
            return &k->tmpfs;
        }
        fs_path = path;
        return &k->rootfs;
    }
    fs_path = path;
    return t->cwd_in_tmp ? &k->tmpfs : &k->rootfs;
}

// ===========================================================================
// dispatch
// ===========================================================================
SResult Kernel::dispatch(Task* t) {
    s64 a0 = t->sc_a[0], a1 = t->sc_a[1], a2 = t->sc_a[2], a3 = t->sc_a[3];
    switch (t->cur_syscall) {
        case SYS_READ:      return sc_read(t, a0, a1, a2, a3);
        case SYS_WRITE:     return sc_write(t, a0, a1, a2, a3);
        case SYS_OPENF:     return sc_open(t, a0, a1, a2, a3);
        case SYS_CLOSE:     return sc_close(t, a0, a1, a2, a3);
        case SYS_LSEEK:     return sc_lseek(t, a0, a1, a2, a3);
        case SYS_PIPE:      return sc_pipe(t, a0, a1, a2, a3);
        case SYS_FORK:      return sc_fork(t, a0, a1, a2, a3);
        case SYS_EXECVE:    return sc_execve(t, a0, a1, a2, a3);
        case SYS_WAITPID:   return sc_waitpid(t, a0, a1, a2, a3);
        case SYS_EXIT:      return sc_exit(t, a0, a1, a2, a3);
        case SYS_GETPID:    return sc_getpid(t, a0, a1, a2, a3);
        case SYS_GETPPID:   return sc_getppid(t, a0, a1, a2, a3);
        case SYS_KILL:      return sc_kill(t, a0, a1, a2, a3);
        case SYS_NICE:      return sc_nice(t, a0, a1, a2, a3);
        case SYS_MMAP:      return sc_mmap(t, a0, a1, a2, a3);
        case SYS_MUNMAP:    return sc_munmap(t, a0, a1, a2, a3);
        case SYS_YIELD:     return sc_yield(t, a0, a1, a2, a3);
        case SYS_NANOSLEEP: return sc_nanosleep(t, a0, a1, a2, a3);
        case SYS_GETTIME:   return sc_gettime(t, a0, a1, a2, a3);
        case SYS_MKDIR:     return sc_mkdir(t, a0, a1, a2, a3);
        case SYS_RMDIR:     return sc_rmdir(t, a0, a1, a2, a3);
        case SYS_UNLINK:    return sc_unlink(t, a0, a1, a2, a3);
        case SYS_RENAME:    return sc_rename(t, a0, a1, a2, a3);
        case SYS_STAT:      return sc_stat(t, a0, a1, a2, a3);
        case SYS_GETCWD:    return sc_getcwd(t, a0, a1, a2, a3);
        case SYS_CHDIR:     return sc_chdir(t, a0, a1, a2, a3);
        case SYS_READDIR:   return sc_readdir(t, a0, a1, a2, a3);
        case SYS_UNAME:     return sc_uname(t, a0, a1, a2, a3);
        case SYS_SOCKET:    return sc_socket(t, a0, a1, a2, a3);
        case SYS_BIND:      return sc_bind(t, a0, a1, a2, a3);
        case SYS_LISTEN:    return sc_listen(t, a0, a1, a2, a3);
        case SYS_ACCEPT:    return sc_accept(t, a0, a1, a2, a3);
        case SYS_CONNECT:   return sc_connect(t, a0, a1, a2, a3);
        case SYS_SEND:      return sc_send(t, a0, a1, a2, a3);
        case SYS_RECV:      return sc_recv(t, a0, a1, a2, a3);
        case SYS_PING:      return sc_ping(t, a0, a1, a2, a3);
        case SYS_RESOLVE:   return sc_resolve(t, a0, a1, a2, a3);
        case SYS_SIGNAL:    return sc_signal(t, a0, a1, a2, a3);
        case SYS_NETINFO:   return sc_netinfo(t, a0, a1, a2, a3);
        case SYS_PS:        return sc_ps(t, a0, a1, a2, a3);
        case SYS_MEMINFO:   return sc_meminfo(t, a0, a1, a2, a3);
        case SYS_FORKPREP:  return sc_forkprep(t, a0, a1, a2, a3);
        case SYS_SET_CHILD: return sc_setchild(t, a0, a1, a2, a3);
        case SYS_DUP2:      return sc_dup2(t, a0, a1, a2, a3);
        case SYS_PUTSTR:    return sc_putstr(t, a0, a1, a2, a3);
        case SYS_COPYIN:    return sc_copyin(t, a0, a1, a2, a3);
        case SYS_COPYOUT:   return sc_copyout(t, a0, a1, a2, a3);
        default:            return SResult{-(s64)E_NOSYS, nullptr};
    }
}

SResult Kernel::call_syscall(Task* t, u32 num, s64 a0, s64 a1, s64 a2, s64 a3) {
    t->cur_syscall = num;
    t->sc_a[0] = a0; t->sc_a[1] = a1; t->sc_a[2] = a2; t->sc_a[3] = a3;
    return dispatch(t);
}

// ===========================================================================
// file I/O
// ===========================================================================
SResult Kernel::sc_read(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    int fd = (int)a0;
    va_t va = (va_t)a1;
    u32 n = (u32)a2;
    if (fd < 0 || fd >= MAXFD || !t->fd[fd]) return SResult{-(s64)E_BADF, nullptr};
    File* f = t->fd[fd];
    if (n == 0) return SResult{0, nullptr};
    if (n > 0x100000) n = 0x100000;
    u8* tmp = kheap.alloc(n);
    if (!tmp) return SResult{-(s64)E_NOMEM, nullptr};
    s64 r = (f->vops && f->vops->read) ? f->vops->read(f, t, tmp, n) : 0;
    if (r == File::FILE_BLOCK) {
        t->blk_buf = va;
        t->blk_n = n;
        t->blk_write = false;
        // (blk_file was set by the vop)
        kheap.release(tmp);
        return SResult{SC_BLOCKED, nullptr};
    }
    if (r > 0 && !cp_to_user(this, t, va, tmp, (u32)r)) r = 0;
    kheap.release(tmp);
    return SResult{r, nullptr};
}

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
        f->fs = nullptr;
        f->dev = d;
        f->ino = nullptr;
    } else {
        u8* p = kheap.alloc(sizeof(File));
        if (!p) return SResult{-(s64)E_NOMEM, nullptr};
        f = (File*)p;
        f->vops = &FS_VOPS;
        f->fs = fs;
        f->dev = nullptr;
        f->ino = ino;
    }
    f->off = 0;
    f->flags = flags & (O_RDWR | O_APPEND);   // access mode + append; C/TRUNC are open-time only
    f->refcnt = 1;
    f->extra = 0;

    int fd = alloc_fd(t);
    if (fd < 0) { kheap.release((u8*)f); return SResult{-(s64)E_BADF, nullptr}; }
    t->fd[fd] = f;
    return SResult{fd, nullptr};
}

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

SResult Kernel::sc_lseek(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    int fd = (int)a0;
    if (fd < 0 || fd >= MAXFD || !t->fd[fd]) return SResult{-(s64)E_BADF, nullptr};
    File* f = t->fd[fd];
    s64 r = (f->vops && f->vops->lseek) ? f->vops->lseek(f, a1, (int)a2) : -E_IO;
    return SResult{r, nullptr};
}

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

// ===========================================================================
// directory ops
// ===========================================================================
SResult Kernel::sc_mkdir(Task* t, s64 a0, s64 a1, s64, s64) {
    std::string path = user_cstr(this, t, (va_t)a0, (u32)a1);
    if (path.empty()) return SResult{-(s64)E_NOENT, nullptr};
    std::string fs_path;
    UnixFs* fs = pick_fs(this, t, path, fs_path);
    Inode* parent = nullptr;
    std::string name;
    int r = fs->resolve_parent(t->cwd, fs_path.c_str(), &parent, &name);
    if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos
    u32 n = 0;
    r = fs->mkdir_in(fs->ino_index(parent), name.c_str(), &n);
    if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos
    return SResult{0, nullptr};
}

SResult Kernel::sc_rmdir(Task* t, s64 a0, s64 a1, s64, s64) {
    std::string path = user_cstr(this, t, (va_t)a0, (u32)a1);
    std::string fs_path;
    UnixFs* fs = pick_fs(this, t, path, fs_path);
    int r = fs->rmdir(t->cwd, fs_path.c_str());
    if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos
    return SResult{0, nullptr};
}

SResult Kernel::sc_unlink(Task* t, s64 a0, s64 a1, s64, s64) {
    std::string path = user_cstr(this, t, (va_t)a0, (u32)a1);
    std::string fs_path;
    UnixFs* fs = pick_fs(this, t, path, fs_path);
    int r = fs->unlink(t->cwd, fs_path.c_str());
    if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos
    return SResult{0, nullptr};
}

SResult Kernel::sc_rename(Task* t, s64 a0, s64 a1, s64 a2, s64 a3) {
    std::string oldp = user_cstr(this, t, (va_t)a0, (u32)a1);
    std::string newp = user_cstr(this, t, (va_t)a2, (u32)a3);
    std::string fp1, fp2;
    UnixFs* f1 = pick_fs(this, t, oldp, fp1);
    UnixFs* f2 = pick_fs(this, t, newp, fp2);
    if (f1 != f2) return SResult{-(s64)E_BADF, nullptr};   // no cross-fs rename
    int r = f1->rename(t->cwd, fp1.c_str(), fp2.c_str());
    if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos
    return SResult{0, nullptr};
}

SResult Kernel::sc_stat(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    std::string path = user_cstr(this, t, (va_t)a0, (u32)a1);
    va_t va = (va_t)a2;
    std::string fs_path;
    UnixFs* fs = pick_fs(this, t, path, fs_path);
    Inode* ino = nullptr;
    int r = fs->resolve(t->cwd, fs_path.c_str(), &ino, nullptr);
    if (r) return SResult{(s64)r, nullptr};      // negative errno
    if (!ino) return SResult{-(s64)E_NOENT, nullptr};
    StatInfo si{};
    si.ino = fs->ino_index(ino);
    si.mode = ino->mode;
    si.size = ino->size;
    si.links = ino->links;
    si.atime = ino->atime;
    si.mtime = ino->mtime;
    si.type = ino->type;
    if (!cp_to_user(this, t, va, (u8*)&si, sizeof si)) return SResult{-(s64)E_ACCES, nullptr};
    return SResult{0, nullptr};
}

SResult Kernel::sc_getcwd(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0;
    u32 n = (u32)a1;
    if (n == 0) return SResult{-(s64)E_BADF, nullptr};
    std::string p;
    UnixFs* fs = t->cwd_in_tmp ? &tmpfs : &rootfs;
    p = fs->path_of(t->cwd);
    if (t->cwd_in_tmp) p = "/tmp" + (p == "/" ? "" : p);
    if (p.size() + 1 > n) n = (u32)p.size() + 1;   // truncate
    if (!cp_to_user(this, t, va, (u8*)p.data(), n)) return SResult{-(s64)E_ACCES, nullptr};
    return SResult{n, nullptr};
}

SResult Kernel::sc_chdir(Task* t, s64 a0, s64 a1, s64, s64) {
    std::string path = user_cstr(this, t, (va_t)a0, (u32)a1);
    if (path.empty()) return SResult{-(s64)E_NOENT, nullptr};
    std::string fs_path;
    UnixFs* fs = pick_fs(this, t, path, fs_path);
    Inode* ino = nullptr;
    int r = fs->resolve(t->cwd, fs_path.c_str(), &ino, nullptr);
    if (r) return SResult{(s64)r, nullptr};      // negative errno
    if (!ino) return SResult{-(s64)E_NOENT, nullptr};
    if (ino->type != 2) return SResult{-(s64)E_NOTDIR, nullptr};
    t->cwd = fs->ino_index(ino);          // 1-based inode number (resolve() convention)
    t->cwd_in_tmp = (fs == &tmpfs);
    return SResult{0, nullptr};
}

SResult Kernel::sc_readdir(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    int fd = (int)a0;
    va_t va = (va_t)a1;
    u32 n = (u32)a2;
    if (fd < 0 || fd >= MAXFD || !t->fd[fd]) return SResult{-(s64)E_BADF, nullptr};
    File* f = t->fd[fd];
    if (!f->ino || f->ino->type != 2) return SResult{-(s64)E_NOTDIR, nullptr};
    UnixFs* fs = (UnixFs*)f->fs;
    std::vector<DirEnt> ents;
    int r = fs->readdir(f->ino, ents);
    if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos
    u32 start = f->off / (u32)sizeof(DirEnt);
    u32 maxent = n / (u32)sizeof(DirEnt);
    u32 cnt = 0;
    for (u32 i = start; i < ents.size() && cnt < maxent; i++, cnt++) {
        if (!cp_to_user(this, t, va + cnt * (u32)sizeof(DirEnt),
                        (const u8*)&ents[i], (u32)sizeof(DirEnt)))
            break;
    }
    f->off = (start + cnt) * (u32)sizeof(DirEnt);
    return SResult{(s64)cnt, nullptr};
}

// ===========================================================================
// memory
// ===========================================================================
SResult Kernel::sc_mmap(Task* t, s64 a0, s64, s64, s64) {
    u32 len = (u32)a0;
    if (len == 0) return SResult{-(s64)E_BADF, nullptr};
    u32 pages = (len + PAGE - 1) / PAGE;
    u32 start = t->heap_brk;
    u32 end = start + pages * PAGE;
    if (start < HEAP_LO || end > HEAP_MAX) return SResult{-(s64)E_NOMEM, nullptr};
    t->heap_brk = end;
    return SResult{(s64)start, nullptr};      // pages materialize on first touch
}

SResult Kernel::sc_munmap(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0;
    u32 len = (u32)a1;
    if (len == 0 || va > UINT32_MAX - len) return SResult{-(s64)E_BADF, nullptr};
    va_t first = va & ~(va_t)(PAGE - 1);
    va_t last = (va + len - 1) & ~(va_t)(PAGE - 1);
    for (va_t page = first; page <= last; page += PAGE) {
        PTE& p = t->pt.pte(page);
        if (!p.present()) continue;
        if (page >= TEXT_LO && page < TEXT_MAX)
            textpool.put(&phys, t->prog_name, (page - TEXT_LO) / PAGE);
        else if (p.flags & PTE_COW)
            phys.unshare((int)p.pfn);
        else
            phys.free((int)p.pfn);
        p.flags = 0;
    }
    return SResult{0, nullptr};
}

// ===========================================================================
// info syscalls
// ===========================================================================
SResult Kernel::sc_uname(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0;
    u32 n = (u32)a1;
    if (n < sizeof(UnameInfo)) return SResult{-(s64)E_BADF, nullptr};
    UnameInfo ui{};
    snprintf(ui.os, sizeof ui.os, "mini-os");
    snprintf(ui.release, sizeof ui.release, "1.0");
    snprintf(ui.machine, sizeof ui.machine, "x86_64-sim");
    ui.uptime_ticks = tick_;
    ui.npages = NPAGES;
    ui.used_pages = (NPAGES - phys.free_frames());
    if (!cp_to_user(this, t, va, (u8*)&ui, sizeof ui)) return SResult{-(s64)E_ACCES, nullptr};
    return SResult{0, nullptr};
}

SResult Kernel::sc_ps(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0;
    u32 n = (u32)a1;
    u32 maxent = n / (u32)sizeof(PsInfo);
    u32 cnt = 0;
    for (auto& tp : tasks) {
        Task* x = tp.get();
        if (!x || x->state == TASK_DEAD) continue;
        if (cnt >= maxent) break;
        PsInfo pi{};
        pi.pid = x->pid;
        pi.ppid = x->ppid;
        pi.prio = x->prio;
        memcpy(pi.comm, x->comm, 16);
        switch (x->state) {
            case TASK_RUNNING: pi.state = 'r'; break;
            case TASK_READY:   pi.state = 'R'; break;
            case TASK_BLOCKED: pi.state = 'S'; break;
            case TASK_ZOMBIE:  pi.state = 'Z'; break;
            default:           pi.state = '?'; break;
        }
        pi.ticks_used = x->ticks_used;
        pi.pages = x->pt.mapped_bytes() / PAGE;
        if (!cp_to_user(this, t, va + cnt * (u32)sizeof(PsInfo), (const u8*)&pi,
                        (u32)sizeof(PsInfo)))
            break;
        cnt++;
    }
    return SResult{(s64)cnt, nullptr};
}

SResult Kernel::sc_meminfo(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0;
    u32 n = (u32)a1;
    if (n < sizeof(MemInfo)) return SResult{-(s64)E_BADF, nullptr};
    MemInfo mi{};
    mi.total_pages = NPAGES;
    mi.free_pages = phys.free_frames();
    mi.used_pages = NPAGES - mi.free_pages;
    for (int i = 0; i < NPAGES; i++)
        if (phys.refcnt[i] > 1) mi.cow_frames++;
    mi.text_pool_pages = (u32)textpool.pages.size();
    mi.kheap_allocs = kheap.total_allocs();
    if (!cp_to_user(this, t, va, (u8*)&mi, sizeof mi)) return SResult{-(s64)E_ACCES, nullptr};
    return SResult{0, nullptr};
}

SResult Kernel::sc_netinfo(Task* t, s64 a0, s64 a1, s64, s64) {
    va_t va = (va_t)a0;
    u32 n = (u32)a1;
    if (n < sizeof(NetInfo)) return SResult{-(s64)E_BADF, nullptr};
    NetInfo ni{};
    ni.ip = net.ip;
    strcpy(ni.mac, nic0.mac.str().c_str());
    ni.tx_frames = nic0.tx_frames;
    ni.rx_frames = nic0.rx_frames;
    ni.tx_bytes = nic0.tx_bytes;
    ni.rx_bytes = nic0.rx_bytes;
    ni.seg_tx = net.seg_tx;
    ni.seg_rx = net.seg_rx;
    ni.retrans = net.retrans;
    ni.dropped = net.dropped;
    ni.sockets = (u32)net.socks.size();
    ni.conns = (u32)net.conns.size();
    ni.arp_entries = (u32)net.arp.t.size();
    ni.icmp_replies = (u32)remote.icmp_replies;
    ni.udp_echoes = (u32)remote.udp_echoes;
    ni.http_hits = (u32)remote.http_hits;
    if (!cp_to_user(this, t, va, (u8*)&ni, sizeof ni)) return SResult{-(s64)E_ACCES, nullptr};
    return SResult{0, nullptr};
}

SResult Kernel::sc_resolve(Task* t, s64 a0, s64 a1, s64, s64) {
    std::string name = user_cstr(this, t, (va_t)a0, (u32)a1);
    if (name.empty()) return SResult{-(s64)E_NOENT, nullptr};
    // literal IP?
    {
        size_t dots = name.find('.');
        if (dots != std::string::npos && name.size() <= 15) {
            bool allnum = true;
            for (char c : name)
                if (!((c >= '0' && c <= '9') || c == '.')) { allnum = false; break; }
            if (allnum) return SResult{(s64)ip_u32(name.c_str()), nullptr};
        }
    }
    // /etc/hosts
    Inode* ino = nullptr;
    if (rootfs.open_file(1, "etc/hosts", O_RDONLY, &ino) == 0 && ino) {
        std::string data(ino->size, '\0');
        if (ino->size)
            rootfs.read_data(ino, 0, (u8*)data.data(), ino->size);
        size_t pos = 0;
        while (pos < data.size()) {
            size_t eol = data.find('\n', pos);
            if (eol == std::string::npos) eol = data.size();
            std::string line = data.substr(pos, eol - pos);
            pos = eol + 1;
            // line: "name ip"
            size_t sp = line.find_first_of(" \t");
            if (sp == std::string::npos) continue;
            std::string ln = line.substr(0, sp);
            std::string ip = line.substr(sp + 1);
            if (ln == name) return SResult{(s64)ip_u32(ip.c_str()), nullptr};
        }
    }
    return SResult{-(s64)E_NOENT, nullptr};
}

// ===========================================================================
// signals
// ===========================================================================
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

// ===========================================================================
// sockets
// ===========================================================================
s64 Kernel::do_send(Task*, Socket* s, const u8* data, u32 n) {
    if (s->closed) return -E_NOTCONN;
    if (s->type == SOCK_DGRAM) {
        if (!s->raddr) return -E_NOTCONN;
        if (!s->lport) s->lport = (u16)net.new_ephemeral();
        UdpHdr h{};
        h.sp = s->lport;
        h.dp = s->rport;
        h.len = (u16)(8 + n);
        h.csum = 0;
        std::vector<u8> pkt(8 + n);
        memcpy(pkt.data(), &h, 8);
        if (n) memcpy(pkt.data() + 8, data, n);
        h.csum = l4_cksum(PROTO_UDP, net.ip, s->raddr, 8 + n, pkt.data(), 8);
        memcpy(pkt.data() + 6, &h.csum, 2);
        net.ip_output(s->raddr, pkt.data(), (u32)pkt.size(), PROTO_UDP);
        return (s64)n;
    }
    TcpConn* c = s->conn;
    if (!c || c->state < 4) return -E_NOTCONN;
    net.tcp_segment(c, data, n);
    return (s64)n;
}

s64 Kernel::do_recv(Task* t, Socket* s, u8* buf, u32 n) {
    if (s->closed) return -E_NOTCONN;
    if (!s->rx.empty()) {
        u32 cnt = std::min<u32>(n, (u32)s->rx.size());
        memcpy(buf, s->rx.data(), cnt);
        if (s->type == SOCK_DGRAM)
            s->rx.clear();                    // datagram semantics: consume all
        else {
            s->rx.erase(s->rx.begin(), s->rx.begin() + cnt);
            s->rx_off += cnt;
        }
        return (s64)cnt;
    }
    if (s->type == SOCK_STREAM && s->eof) return 0;
    s->wait_rd = t;
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_SOCKET;
    t->block_key = (u64)s;
    return File::FILE_BLOCK;
}

SResult Kernel::sc_socket(Task* t, s64 a0, s64 a1, s64, s64) {
    int type = (int)a0;
    u16 port = (u16)a1;
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return SResult{-(s64)E_BADF, nullptr};
    Socket* s = new Socket();
    s->k = this;
    s->owner = t;
    s->type = type;
    if (type == SOCK_DGRAM) {
        if (port) {
            for (auto* o : net.socks)
                if (o->type == SOCK_DGRAM && o->lport == port) { delete s; return SResult{-(s64)E_ADDRINUSE, nullptr}; }
            s->lport = port;
        }
        s->laddr = net.ip;
    }
    net.socks.push_back(s);
    int fd = alloc_fd(t);
    if (fd < 0) {
        for (auto it = net.socks.begin(); it != net.socks.end(); ++it)
            if (*it == s) { net.socks.erase(it); break; }
        delete s;
        return SResult{-(s64)E_BADF, nullptr};
    }
    u8* p = kheap.alloc(sizeof(File));
    if (!p) return SResult{-(s64)E_NOMEM, nullptr};
    File* f = (File*)p;
    f->vops = &SOCK_VOPS;
    f->fs = nullptr;
    f->dev = s;
    f->ino = nullptr;
    f->off = 0;
    f->flags = O_RDWR;
    f->refcnt = 1;
    f->extra = 0;
    t->fd[fd] = f;
    return SResult{fd, nullptr};
}

SResult Kernel::sc_bind(Task* t, s64 a0, s64 a1, s64, s64) {
    SResult err;
    Socket* s = sock_of(t, (int)a0, &err);
    if (!s) return err;
    u16 port = (u16)a1;
    if (port == 0) return SResult{-(s64)E_BADF, nullptr};
    for (auto* o : net.socks)
        if (o != s && o->lport == port && o->type == s->type)
            return SResult{-(s64)E_ADDRINUSE, nullptr};
    s->lport = port;
    s->laddr = net.ip;
    return SResult{0, nullptr};
}

SResult Kernel::sc_listen(Task* t, s64 a0, s64, s64, s64) {
    SResult err;
    Socket* s = sock_of(t, (int)a0, &err);
    if (!s) return err;
    if (s->type != SOCK_STREAM) return SResult{-(s64)E_BADF, nullptr};
    if (s->conn) return SResult{-(s64)E_BADF, nullptr};
    if (!s->lport) s->lport = (u16)net.new_ephemeral();
    for (auto* c : net.conns)
        if (c->is_listener && c->lport == s->lport)
            return SResult{-(s64)E_ADDRINUSE, nullptr};
    TcpConn* L = new TcpConn();
    L->k = this;
    L->net = &net;
    L->lip = net.ip;
    L->lport = s->lport;
    L->state = 1;                            // LISTEN
    L->is_listener = true;
    L->sock = s;
    L->created_tick = tick_;
    net.conns.push_back(L);
    return SResult{0, nullptr};
}

SResult Kernel::sc_accept(Task* t, s64 a0, s64, s64, s64) {
    SResult err;
    Socket* s = sock_of(t, (int)a0, &err);
    if (!s) return err;
    if (s->type != SOCK_STREAM) return SResult{-(s64)E_BADF, nullptr};
    if (!s->pending.empty()) {
        TcpConn* c = s->pending.front();
        s->pending.erase(s->pending.begin());
        return SResult{(s64)c->accept_fd, nullptr};
    }
    s->wait_acc = t;
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_ACCEPT;
    t->block_key = (u64)s;
    return SResult{SC_BLOCKED, nullptr};
}

SResult Kernel::sc_connect(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    SResult err;
    Socket* s = sock_of(t, (int)a0, &err);
    if (!s) return err;
    u32 ip = (u32)a1;
    u16 port = (u16)a2;
    if ((ip >> 24) == 127) ip = net.ip;   // loopback: talk to ourselves; the
    // L4 checksums and 4-tuple matching are then all consistent (ip_output
    // rewrites a 127.x dst to our ip, which would break the pseudo-header).
    if (s->type == SOCK_DGRAM) {
        s->raddr = ip;
        s->rport = port;
        return SResult{0, nullptr};
    }
    // re-entrant connect (retry after -EINTR): a handshake may already be
    // in flight on this socket
    if (s->conn) {
        if (s->conn->state == 2) {                    // SYN_SENT: wait again
            s->wait_ct = t;
            t->state = TASK_BLOCKED;
            t->block_reason = BLK_CONNECT;
            t->block_key = (u64)s;
            return SResult{SC_BLOCKED, nullptr};
        }
        if (s->conn->state >= 4) return SResult{0, nullptr};   // established
        return SResult{-(s64)E_NOTCONN, nullptr};
    }
    if (!s->lport) { s->lport = (u16)net.new_ephemeral(); s->laddr = net.ip; }

    TcpConn* c = new TcpConn();
    c->k = this;
    c->net = &net;
    c->lip = net.ip;
    c->lport = s->lport;
    c->rip = ip;
    c->rport = port;
    c->state = 2;                            // SYN_SENT
    c->iss = tcp_rand((u32)tick_ ^ port ^ (u32)t->pid);
    c->snd_nxt = c->iss;
    c->rcv_nxt = 0;
    c->sock = s;
    c->created_tick = tick_;
    s->conn = c;
    net.conns.push_back(c);
    net.tcp_segment(c, nullptr, 0, true, false, false);   // SYN

    // Loopback is delivered synchronously (ip_output -> ip_input), so the
    // whole handshake may already be complete before we can start waiting.
    if (c->state >= 4) return SResult{0, nullptr};

    s->wait_ct = t;
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_CONNECT;
    t->block_key = (u64)s;
    return SResult{SC_BLOCKED, nullptr};
}

SResult Kernel::sc_send(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    SResult err;
    Socket* s = sock_of(t, (int)a0, &err);
    if (!s) return err;
    va_t va = (va_t)a1;
    u32 n = (u32)a2;
    if (n == 0) return SResult{0, nullptr};
    if (n > 0x100000) n = 0x100000;
    u8* tmp = kheap.alloc(n);
    if (!tmp) return SResult{-(s64)E_NOMEM, nullptr};
    if (!cp_from_user(this, t, va, tmp, n)) { kheap.release(tmp); return SResult{-(s64)E_ACCES, nullptr}; }
    s64 r = do_send(t, s, tmp, n);
    kheap.release(tmp);
    return SResult{r, nullptr};
}

SResult Kernel::sc_recv(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    SResult err;
    Socket* s = sock_of(t, (int)a0, &err);
    if (!s) return err;
    va_t va = (va_t)a1;
    u32 n = (u32)a2;
    if (n == 0) return SResult{0, nullptr};
    if (n > 0x100000) n = 0x100000;
    u8* tmp = kheap.alloc(n);
    if (!tmp) return SResult{-(s64)E_NOMEM, nullptr};
    s64 r = do_recv(t, s, tmp, n);
    if (r == File::FILE_BLOCK) {
        t->blk_file = t->fd[(int)a0];        // so wake_task can re-run do_recv
        t->blk_buf = va;
        t->blk_n = n;
        t->blk_write = false;
        kheap.release(tmp);
        return SResult{SC_BLOCKED, nullptr};
    }
    kheap.release(tmp);
    return SResult{r, nullptr};
}

SResult Kernel::sc_ping(Task* t, s64 a0, s64, s64, s64) {
    u32 ip = (u32)a0;
    s64 r = net.ping_start(ip, t);
    if (r) return SResult{r, nullptr};
    return SResult{SC_BLOCKED, nullptr};     // rtt arrives when the task wakes
}

// ===========================================================================
// fork/exec plumbing
// ===========================================================================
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

SResult Kernel::sc_putstr(Task* t, s64 a0, s64 a1, s64, s64) {
    // fast path for string literals: the source is a host pointer
    const u8* src = (const u8*)(uintptr_t)a0;
    u32 len = (u32)a1;
    Device* d = device(1);
    if (!d || !src || len == 0) return SResult{0, nullptr};
    s64 r = d->write(nullptr, t, src, len);
    return SResult{r, nullptr};
}

SResult Kernel::sc_copyin(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    const u8* src = (const u8*)(uintptr_t)a0;
    u32 n = (u32)a1;
    va_t va = (va_t)a2;
    if (!src || n == 0 || va > UINT32_MAX - n) return SResult{-(s64)E_BADF, nullptr};
    if (n > 0x100000) n = 0x100000;
    if (cp_to_user(this, t, va, src, n)) return SResult{(s64)n, nullptr};
    return SResult{-(s64)E_ACCES, nullptr};
}

SResult Kernel::sc_copyout(Task* t, s64 a0, s64 a1, s64 a2, s64) {
    va_t va = (va_t)a0;
    u32 n = (u32)a1;
    u8* dst = (u8*)(uintptr_t)a2;
    if (!dst || n == 0 || va > UINT32_MAX - n) return SResult{-(s64)E_BADF, nullptr};
    if (n > 0x100000) n = 0x100000;
    if (cp_from_user(this, t, va, dst, n)) return SResult{(s64)n, nullptr};
    return SResult{-(s64)E_ACCES, nullptr};
}
