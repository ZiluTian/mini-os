// process.cpp - fork / execve / wait / exit / kill / nice
#include "kernel.h"
#include <cstring>

// ---------------------------------------------------------------------------
// "binaries": MPB1 format stored in /bin/<name>
//   "MPB1" | u32 registry index | u32 rodata len | rodata bytes
// execve loads these from the filesystem, verifies them, and maps the rodata
// as the process's (shared, read-only) text segment.
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// fork: duplicate the PCB; copy the page table; COW-share the frames.
// The child starts a *new* coroutine: its custom child entry if the program
// registered one, else kernel_fork_entry (exec the staged program / exit).
// ---------------------------------------------------------------------------
Task* Kernel::do_fork(Task* parent) {
    Task* c = alloc_task();
    c->ppid = parent->pid;
    c->pt.clone_from(parent->pt);            // deep copy of the page tables

    // copy the address-space bookkeeping
    c->heap_brk = parent->heap_brk;
    c->prog_name = parent->prog_name;
    c->text_pages = parent->text_pages;
    c->scratch_va = parent->scratch_va;
    c->scratch_len = parent->scratch_len;
    c->fg_jobs.clear();                  // a child is never a shell

    // files: share the open file descriptions
    for (int i = 0; i < MAXFD; i++) {
        c->fd[i] = parent->fd[i];
        if (c->fd[i]) c->fd[i]->refcnt++;
    }
    c->cwd = parent->cwd;

    // signals / scheduling
    for (int i = 0; i < NSIG + 1; i++) c->sig_action[i] = parent->sig_action[i];
    c->prio = parent->prio;
    memcpy(c->comm, parent->comm, 16);
    c->slice = QUANTA;
    c->state = TASK_NEW;
    c->exited = false;
    c->exit_code = 0;
    c->ticks_used = 0;
    c->pending_sig.clear();
    c->block_reason = BLK_NONE;
    c->cur_syscall = 0;
    c->pending = SResult{0, nullptr};

    // fork/exec staging & child policy (moved to the child)
    c->child_entry = parent->child_entry;  // policy: inherited, not consumed
    c->exec_requested = parent->exec_requested;
    c->exec_path = parent->exec_path;
    c->exec_argv = parent->exec_argv;
    c->exec_in = parent->exec_in;
    c->exec_out = parent->exec_out;
    c->cwd_in_tmp = parent->cwd_in_tmp;
    parent->exec_requested = false;
    parent->exec_path.clear();
    parent->exec_argv.clear();
    parent->exec_in = -1;
    parent->exec_out = -1;

    // argv storage
    c->argv_store = parent->argv_store;
    c->argv_ptr = parent->argv_ptr;
    c->argc = parent->argc;

    // share the physical pages (copy-on-write)
    for (int di = 0; di < PageTable::PD_ENTRIES; di++) {
        auto& tpt = c->pt.pd[di];
        if (!tpt) continue;
        for (int i = 0; i < PageTable::PT_ENTRIES; i++) {
            va_t va = (va_t)(di * PageTable::PT_ENTRIES + i) * PAGE;
            PTE& p = tpt->e[i];
            if (!p.present()) continue;
            if (va >= TEXT_LO && va < TEXT_MAX) {
                // shared executable segment: bump the text pool refcount
                textpool.get(&phys, c->prog_name, (va - TEXT_LO) / PAGE, nullptr);
            } else {
                phys.share((int)p.pfn);
                p.flags |= PTE_COW;
                // mark the parent's PTE COW too (first write by either copies)
                PTE& pp = parent->pt.pte(va);
                pp.flags |= PTE_COW;
            }
        }
    }

    // the child's coroutine
    c->co = c->child_entry ? c->child_entry(c) : kernel_fork_entry(c);
    c->co.promise().self = c;
    c->drive = c->co;              // the kernel resumes the child's entry

    c->state = TASK_READY;
    ready[c->prio].push_back(c);
    return c;
}

// ---------------------------------------------------------------------------
// execve: replace the task's image.
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// syscalls
// ---------------------------------------------------------------------------
SResult Kernel::sc_fork(Task* t, s64, s64, s64, s64) {
    Task* c = do_fork(t);
    return SResult{(s64)c->pid, nullptr};
}

SResult Kernel::sc_execve(Task* t, s64, s64, s64, s64) {
    int r = do_execve(t);
    return SResult{(s64)r, nullptr};
}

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

SResult Kernel::sc_exit(Task* t, s64 a0, s64, s64, s64) {
    task_terminate(t, (int)a0);
    return SResult{0, nullptr};
}

SResult Kernel::sc_getpid(Task* t, s64, s64, s64, s64) {
    return SResult{(s64)t->pid, nullptr};
}

SResult Kernel::sc_getppid(Task* t, s64, s64, s64, s64) {
    return SResult{(s64)t->ppid, nullptr};
}

SResult Kernel::sc_kill(Task*, s64 a0, s64 a1, s64, s64) {
    Task* v = task((u32)a0);
    if (!v) return SResult{-(s64)E_NOENT, nullptr};
    int r = do_kill(v, (int)a1);
    return SResult{(s64)r, nullptr};
}

SResult Kernel::sc_nice(Task* t, s64 a0, s64, s64, s64) {
    int np = t->prio + (int)a0;
    if (np < 0) np = 0;
    if (np >= NPRIORITY) np = NPRIORITY - 1;
    if (np == t->prio) return SResult{0, nullptr};
    if (t->state == TASK_READY && current_ != t) {
        for (auto& q : ready)
            for (auto it = q.begin(); it != q.end(); ++it)
                if (*it == t) { q.erase(it); break; }
    }
    t->prio = np;
    if (t->state == TASK_READY && current_ != t)
        ready[np].push_back(t);
    return SResult{0, nullptr};
}

SResult Kernel::sc_yield(Task* t, s64, s64, s64, s64) {
    t->state = TASK_READY;
    t->slice = 0;                      // forces "back of the line"
    return SResult{0, nullptr};
}

SResult Kernel::sc_nanosleep(Task* t, s64 a0, s64, s64, s64) {
    u32 ms = (u32)a0;
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_NAP;
    t->block_key = tick_ + (ms + 9) / 10;
    return SResult{SC_BLOCKED, nullptr};
}

SResult Kernel::sc_gettime(Task* t, s64, s64, s64, s64) {
    // i = simulated monotonic ms (100 Hz tick = 10 ms each); p (reinterpreted)
    // = kernel tick counter. The OS has no host clock of its own.
    (void)t;
    return SResult{(s64)(tick_ * 10), (u8*)(uintptr_t)tick_};
}

// A program registers its child policy by passing a coroutine factory:
//   static TaskCo server_child(Task* me) { ... }
//   co_await os::setchild(me, (s64)&server_child);
// Coroutine functions have an ordinary function signature, so a plain
// function pointer is enough for the ABI.
SResult Kernel::sc_setchild(Task* t, s64 a0, s64, s64, s64) {
    auto fn = (TaskCo (*)(Task*))a0;
    if (!fn) return SResult{-(s64)E_NOENT, nullptr};
    t->child_entry = fn;
    return SResult{0, nullptr};
}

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
