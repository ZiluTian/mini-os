// kernel.cpp - boot, main run loop, interrupt handling, MMU, signals
#include "kernel.h"
#include "uio.h"
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <chrono>

// ---------------------------------------------------------------------------
// ConsoleSink
// ---------------------------------------------------------------------------
void HostSink::write(const char* s, size_t n) {
    std::fwrite(s, 1, n, stdout);
    std::fflush(stdout);
}

// ---------------------------------------------------------------------------
// construction / boot
// ---------------------------------------------------------------------------
Kernel::Kernel(Options o) : opt(std::move(o)), rootfs(false), tmpfs(true),
                            owned_sink(nullptr), sink(nullptr) {
    g_minos_tick_ptr = &tick_;
    if (sink == nullptr) {
        if (opt.sink) sink = opt.sink;
        else { owned_sink = std::make_unique<HostSink>(); sink = owned_sink.get(); }
    }
    console.k = this;
}

Kernel::~Kernel() {
    if (timer_thr_.joinable()) timer_thr_.join();
    if (kb_thr_.joinable()) kb_thr_.join();
    g_minos_tick_ptr = nullptr;   // don't leave a dangling pointer to our tick_
}

static const char* BANNER =
"      .===============================.\n"
"      |        M I N I - O S          |\n"
"      |  C++20 kernel, 100 Hz tick    |\n"
"      '==============================='\n";

int Kernel::boot() {
    if (!opt.quiet) kprint(BANNER);
    kprint("[ 0.000] mini-os 1.0 (c++20/x64) booting...\n");
    kprint("[ 0.000] physical memory: %d frames x %d B = %d MB\n",
           (int)NPAGES, (int)PAGE, PHYS_BYTES / (1024 * 1024));

    // ---- block device + root filesystem --------------------------------
    std::string img = opt.disk_path;
    int r = rootfs.open_image(img);
    if (r < 0) {
        kprint("[ 0.001] no valid filesystem on %s, formatting...\n", img.c_str());
        if (rootfs.format(img) != 0) { kprint("mkfs failed\n"); return 1; }
    } else {
        kprint("[ 0.001] mounted root filesystem (%s)\n", img.c_str());
    }
    tmpfs.format("");  // ram fs needs no image; its root inode *is* /tmp
    // build the standard tree (no-op for directories that already exist)
    auto dir_ino = [&](UnixFs* fs, u32 parent, const char* nm) -> u32 {
        u32 n = 0;
        if (fs->mkdir_in(parent, nm, &n) != 0) {
            std::vector<DirEnt> ents;
            fs->readdir(fs->ino(parent), ents);
            for (auto& e : ents) if (strcmp(e.name, nm) == 0) { n = e.ino; break; }
        }
        return n;
    };
    u32 bin_ino  = dir_ino(&rootfs, 1, "bin");
    u32 etc_ino  = dir_ino(&rootfs, 1, "etc");
    u32 dev_ino  = dir_ino(&rootfs, 1, "dev");
    u32 www_ino  = dir_ino(&rootfs, 1, "www");
    if (!bin_ino || !etc_ino || !dev_ino || !www_ino) { kprint("std tree init failed\n"); return 1; }
    // /dev nodes
    fs_mkdev_inode(&rootfs, dev_ino, "console", 1);
    fs_mkdev_inode(&rootfs, dev_ino, "null", 2);
    // /etc files
    u32 f = 0;
    if (rootfs.create_in(etc_ino, "hostname", &f) == 0 && f)
        rootfs.write_data(rootfs.ino(f), 0, (const u8*)"mini-os", 7);
    if (rootfs.create_in(etc_ino, "hosts", &f) == 0 && f)
        rootfs.write_data(rootfs.ino(f), 0,
            (const u8*)"localhost 127.0.0.1\nremote 192.168.1.2\nmini-os 192.168.1.1\n", 62);
    // /www content (served by the built-in httpd)
    if (rootfs.create_in(www_ino, "index.html", &f) == 0 && f) {
        const char* html =
            "<html><body style='background:#0c0c1e;color:#7fdcff;font:14px monospace'>"
            "<pre>\n"
            "  +------------------------------------+\n"
            "  |  hello from /www on the MIN-OS    |\n"
            "  |  disk-backed unix fs, tcp over a  |\n"
            "  |  virtual ethernet, c++20 kernel   |\n"
            "  +------------------------------------+\n"
            "  this page was served by the httpd\n"
            "  program running in this kernel.\n\n</pre></body></html>\n";
        rootfs.write_data(rootfs.ino(f), 0, (const u8*)html, (u32)strlen(html));
    }
    kprint("[ 0.002] tmpfs mounted at /tmp, devices registered in /dev\n");

    // ---- network ---------------------------------------------------------
    nic0.mac = MacAddr::parse("52:54:00:00:00:01");
    nic1.mac = MacAddr::parse("52:54:00:00:00:02");
    nic0.ip = "192.168.1.1";
    nic1.ip = "192.168.1.2";
    cable.attach(&nic0);
    cable.attach(&nic1);
    cable.deliver = [this](Nic* n, const EtherFrame& f) { this->on_net_frame(n, f); };

    net.k = this;
    net.nic = &nic0;
    net.ip  = ip_u32("192.168.1.1");

    remote.k = this;
    remote.nic = &nic1;
    remote.ip  = ip_u32("192.168.1.2");
    kprint("[ 0.003] eth0 up: 192.168.1.1/24, remote host 192.168.1.2 on cable\n");

    // make sure /bin is populated with the "binaries" of all built-in programs
    populate_bin();

    // ---- first process: the shell (pid 1) --------------------------------
    Task* init = alloc_task();
    init->pid = 1;
    init->ppid = 0;
    strcpy(init->comm, "sh");
    init->prio = 10;
    // stdin/stdout/stderr = /dev/console (two open file descriptions)
    File* c0 = open_dev(1, O_RDWR);
    File* c1 = open_dev(1, O_RDWR);
    if (!c0 || !c1) { kprint("console init failed\n"); return 1; }
    init->fd[0] = c0;
    init->fd[1] = c1;
    init->fd[2] = c1;
    c1->refcnt = 2;
    init->exec_path = "/bin/sh";
    init->exec_argv = { "sh" };
    kprint("[ 0.004] starting init: /bin/sh (pid 1)\n");

    // install the shell coroutine via a synchronous execve
    init->exec_requested = true;
    if (do_execve(init) != 0) { kprint("execve /bin/sh failed\n"); return 1; }
    init->state = TASK_READY;
    ready[init->prio].push_back(init);

    // ---- scripted / demo input ------------------------------------------
    if (!opt.input.empty()) {
        for (auto& line : opt.input) console.key(line + "\n");
        console.mark_eof();
        input_done_ = true;
    } else if (!opt.input_file.empty()) {
        // typed-in feeder thread (demo mode)
        kb_thr_ = std::thread([this]() {
            std::FILE* fp = std::fopen(opt.input_file.c_str(), "r");
            if (!fp) { console.mark_eof(); input_done_ = true; return; }
            char buf[1024];
            while (std::fgets(buf, sizeof buf, fp)) {
                size_t n = strlen(buf);
                while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
                if (halted_) break;
                inject_key(std::string(buf, n) + "\n");
            }
            std::fclose(fp);
            console.mark_eof();
            input_done_ = true;
        });
    }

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
    kprint("[ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.\n");
    return 0;
}

// ---------------------------------------------------------------------------
// IRQ plumbing
// ---------------------------------------------------------------------------
void Kernel::inject_tick() {
    {
        std::lock_guard<std::mutex> g(irq_mu_);
        if (halted_) return;
        irqs_.push_back({Irq::TICK, ""});
    }
    irq_cv_.notify_all();
}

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

void Kernel::on_key(const std::string& bytes) {
    for (char ch : bytes) {
        if (ch == '\x03') {                       // Ctrl+C -> SIGINT to fg
            // the console reader (the shell, blocked in read_line), plus any
            // task blocked in waitpid (a shell waiting on its foreground job)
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

void Kernel::on_net_frame(Nic* nic, const EtherFrame& f) {
    if (nic == &nic0) net.input_frame(f);
    else              remote.input_frame(f);
}

// ---------------------------------------------------------------------------
// scheduling
// ---------------------------------------------------------------------------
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

Task* Kernel::task(u32 pid) {
    if (pid >= tasks.size()) return nullptr;
    Task* t = tasks[pid].get();
    return (t && t->state != TASK_DEAD) ? t : nullptr;
}

void Kernel::wake_blocked(Task* t) {
    if (t->state != TASK_BLOCKED) return;
    t->block_reason = BLK_NONE;
    t->state = TASK_READY;
    t->slice = QUANTA;
    ready[t->prio].push_back(t);
}

void Kernel::reap_zombies() {
    for (auto& tp : tasks) {
        Task* t = tp.get();
        if (!t) continue;
        if (t->state == TASK_ZOMBIE) {
            Task* p = task(t->ppid);
            if (!p) {                        // orphan or parent gone: kernel reaps
                t->state = TASK_DEAD;
                tp.reset();
            }
            // (live parents are woken + collect from waitpid; see task_terminate)
        } else if (t->state == TASK_DEAD) {
            tp.reset();                      // collected via waitpid: reclaim slot
        }
    }
}

// ---------------------------------------------------------------------------
// signals
// ---------------------------------------------------------------------------
int Kernel::do_kill(Task* victim, int sig) {
    if (!victim || sig < 1 || sig > NSIG) return -E_NOENT;
    if (victim->state == TASK_ZOMBIE) return 0;             // already dead
    if (sig != SIGKILL && victim->sig_action[sig] == -2) return 0;  // ignored
    victim->pending_sig.push_back(sig);
    if (victim->state == TASK_BLOCKED) {
        clear_waiters(victim);   // the syscall will return -EINTR; no device
                                 // may hold a waiter to this task any more
        wake_blocked(victim);
    }
    return 0;
}

// Device drivers, the network stack and the ping table keep raw Task*
// waiters. Clear any that point at t so a later wake never touches a task
// that has died or will be freed. The console outlives all tasks, so its
// pointer is checked unconditionally; block_key is only trusted while the
// task is actually blocked (it goes stale after the wake).
void Kernel::clear_waiters(Task* t) {
    if (console.rd_wait == t) console.rd_wait = nullptr;
    if (t->state != TASK_BLOCKED) return;
    switch (t->block_reason) {
        case BLK_PIPE_RD:
        case BLK_PIPE_WR: {
            PipeDev* p = (PipeDev*)t->block_key;
            if (p) {
                if (p->rd_wait == t) p->rd_wait = nullptr;
                if (p->wr_wait == t) p->wr_wait = nullptr;
            }
            break;
        }
        case BLK_SOCKET:
        case BLK_ACCEPT:
        case BLK_CONNECT: {
            Socket* s = (Socket*)t->block_key;
            if (s) {
                if (s->wait_rd == t) s->wait_rd = nullptr;
                if (s->wait_acc == t) s->wait_acc = nullptr;
                if (s->wait_ct == t) s->wait_ct = nullptr;
            }
            break;
        }
        case BLK_PING: net.drop_task(t); break;
        default: break;
    }
}

void Kernel::kill_task(Task* victim, int sig) { do_kill(victim, sig); }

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
            if (is_write) {
                if (cp_from_user(this, t, t->blk_buf, tmp, t->blk_n) &&
                    f->vops && f->vops->write)
                    r = f->vops->write(f, t, tmp, t->blk_n);
            } else if (f->vops && f->vops->read) {
                r = f->vops->read(f, t, tmp, t->blk_n);
            }
            if (r != File::FILE_BLOCK) {
                if (!is_write && r > 0) cp_to_user(this, t, t->blk_buf, tmp, (u32)r);
                t->pending = SResult{r, nullptr};           // real result
            }
        }
        kheap.release(tmp);
        if (t->state != TASK_BLOCKED) return;              // terminated meanwhile
        if (r == File::FILE_BLOCK) return;                 // still empty: stay blocked
    }
    wake_blocked(t);
}

File* Kernel::open_dev(u32 dev_id, int flags) {
    Device* d = device(dev_id);
    if (!d) return nullptr;
    u8* p = kheap.alloc(sizeof(File));
    if (!p) return nullptr;
    File* f = (File*)p;
    f->vops = &DEV_VOPS;
    f->fs = nullptr;
    f->dev = d;
    f->ino = nullptr;
    f->off = 0;
    f->flags = flags;
    f->refcnt = 1;
    f->extra = 0;
    return f;
}

void Kernel::deliver_signals(Task* t) {
    if (t->pending_sig.empty()) return;
    for (int sig : t->pending_sig) {
        if (t->state != TASK_RUNNING) break;
        int act = (sig <= NSIG) ? t->sig_action[sig] : -1;
        if (act == -2) continue;                 // SIG_IGN
        if (sig == SIGCHLD && act == -1) continue;   // default: zombies only, no kill
        if (sig == SIGKILL || sig == SIGSEGV || act == -1) {
            char buf[96];
            snprintf(buf, sizeof buf,
                     "%s (pid %d) terminated by signal %d\n", t->comm, (int)t->pid, sig);
            kprint(buf);
            task_terminate(t, 128 + sig);
            return;
        }
        // user handler (kernel-registered callback)
        if (act >= 0 && act < (int)handlers.size()) {
            handlers[act](t);
        }
    }
    t->pending_sig.clear();
}

// ---------------------------------------------------------------------------
// task termination
// ---------------------------------------------------------------------------
void Kernel::task_terminate(Task* t, int code) {
    if (t->state == TASK_ZOMBIE || t->state == TASK_DEAD) return;
    clear_waiters(t);            // while state + block_key are still meaningful
    t->exited = true;
    t->exit_code = code;
    t->state = TASK_ZOMBIE;

    // close files
    for (int i = 0; i < MAXFD; i++) {
        if (t->fd[i]) {
            File* f = t->fd[i];
            t->fd[i] = nullptr;
            if (f->vops && f->vops->close) f->vops->close(f);
            if (--f->refcnt == 0) kheap.release((u8*)f);
        }
    }
    // release address space
    release_task_pages(t);
    t->pt.clear();
    t->heap_brk = HEAP_LO;

    // notify parent
    Task* p = task(t->ppid);
    if (p && p->live()) {
        if (p->state == TASK_BLOCKED && p->block_reason == BLK_WAITPID &&
            (p->block_key == t->pid || p->block_key == (u64)(-1))) {
            sc_waitpid_collect(p, (s64)t->pid);   // collect the child now
            p->pending = SResult{(s64)t->pid, (u8*)(uintptr_t)t->exit_code};
            wake_blocked(p);
        } else {
            p->pending_sig.push_back(SIGCHLD);
        }
    } else {
        t->ppid = 0;                        // orphan: kernel reaps
    }

    // the coroutine frames are no longer needed (exit code lives in the PCB)
    for (auto& h : t->helpers) h.destroy();
    t->helpers.clear();
    t->drive = TaskCo{};
    if (t->co) { t->co.destroy(); t->co = TaskCo{}; }
    if (t->exec_co) { t->exec_co.destroy(); t->exec_co = TaskCo{}; }
}

// ---------------------------------------------------------------------------
// the main run loop
// ---------------------------------------------------------------------------
void Kernel::run() {
    running_ = true;
    while (running_ && !halted_) {
        service_irqs();
        if (halted_) break;
        reap_zombies();

        Task* t = next_task();
        if (!t) {
            bool any_live = false;
            for (auto& tp : tasks) if (tp && tp->live()) { any_live = true; break; }
            if (!any_live) break;

            if (!opt.hw_threads) {
                // no hardware: synthesize a tick so time-dependent work
                // (retransmits, sleeps) can make progress
                bool busy = false;
                for (auto& tp : tasks)
                    if (tp && tp->state == TASK_BLOCKED) busy = true;
                if (busy) {
                    if (input_done_ || console.eof) {
                        // no more input can arrive; let in-flight events drain
                        // for a bounded time, then power off - unless a blocked
                        // task is bound to wake on a timer (sleep, ping
                        // timeout), in which case the system makes progress on
                        // its own and the quiet clock must not run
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

        // ---- run one step of t -----------------------------------------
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

        // resume the innermost suspended coroutine (the program itself or a
        // live "libc" helper). The pending value is delivered through the
        // promise, so await_resume() sites see it.
        TaskCo d = (t->drive && !t->drive.done()) ? t->drive : t->co;
        for (;;) {
            d.promise().value = t->pending;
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
                // coroutine that co_awaited it (its await_resume reads the
                // stashed result).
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

        // end of step: park the task if it is still alive. A syscall may have
        // put it straight back in the ready state (yield) or left it running;
        // either way it is not in any ready queue while we run it.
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
    }
    running_ = false;
    halted_ = true;           // stop the host threads (the keyboard thread
                              // spins on !halted_; a power-off that ends the
                              // loop via "no live tasks" sets no HALT event)
    shutdown_all();
}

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

// ---------------------------------------------------------------------------
// MMU: translate user VAs with demand paging + copy-on-write
// ---------------------------------------------------------------------------
u8* Kernel::mmu_touch(Task* t, va_t va, u32 len, bool write) {
    if (len == 0) return nullptr;
    if (va > UINT32_MAX - len) return nullptr;
    va_t first = va & ~(va_t)(PAGE - 1);
    va_t last  = (va + len - 1) & ~(va_t)(PAGE - 1);
    for (va_t page = first; page <= last; page += PAGE) {
        PTE& pte = t->pt.pte(page);
        if (!pte.present()) {
            page_fault(t, page, write);
            if (t->state != TASK_RUNNING) return nullptr;  // SIGSEGV delivered
            PTE& q = t->pt.pte(page);
            if (!q.present()) return nullptr;
        } else if (write) {
            if (!(t->pt.pte(page).flags & PTE_WRITE)) {
                task_terminate(t, 139);     // SIGSEGV (text write etc.)
                return nullptr;
            }
            if (t->pt.pte(page).flags & PTE_COW) {
                int pfn = (int)pte.pfn;
                if (phys.refcnt[pfn] > 1) {
                    int npfn = phys.alloc();
                    if (npfn < 0) { task_terminate(t, 137); return nullptr; } // OOM -> SIGKILL
                    memcpy(phys.ptr(npfn), phys.ptr(pfn), PAGE);
                    pte.pfn = (u32)npfn;
                    pte.flags &= ~PTE_COW;
                    phys.unshare(pfn);
                } else {
                    pte.flags &= ~PTE_COW;   // exclusive now
                }
            }
        }
    }
    // every page in [first, last] is present now; hand back the frame that
    // the first VA actually maps to (callers never span more than one page)
    return phys.ptr((int)t->pt.pte(first).pfn);
}

void Kernel::page_fault(Task* t, va_t va, bool write) {
    // where are demand pages allowed?
    bool in_heap  = (va >= HEAP_LO  && va < HEAP_MAX);
    bool in_data  = (va >= 0x03000000u && va < 0x03C00000u);
    if (!in_heap && !in_data) {
        kprint("segfault: pid %d (%s) at va 0x%08x (write=%d)\n",
               (int)t->pid, t->comm, va, write ? 1 : 0);
        task_terminate(t, 139);
        return;
    }
    int pfn = phys.alloc();
    if (pfn < 0) {
        kprint("out of memory: pid %d (%s)\n", (int)t->pid, t->comm);
        task_terminate(t, 137);
        return;
    }
    memset(phys.ptr(pfn), 0, PAGE);
    PTE& pte = t->pt.pte(va);
    pte.pfn = (u32)pfn;
    // user data pages are always writable (text pages never fault: they are
    // pre-mapped read-only and shared through the TextPool)
    pte.flags = PTE_PRESENT | PTE_USER | PTE_WRITE;
}

void Kernel::release_task_pages(Task* t) {
    for (va_t page = 0; page < 0x04000000; page += (u32)PageTable::PT_ENTRIES * PAGE) {
        int di = (page >> 12) / PageTable::PT_ENTRIES;
        auto& tpt = t->pt.pd[di];
        if (!tpt) continue;
        for (int i = 0; i < PageTable::PT_ENTRIES; i++) {
            va_t va = page + (u32)i * PAGE;
            PTE& p = tpt->e[i];
            if (!p.present()) continue;
            if (va >= TEXT_LO && va < TEXT_MAX) {
                u32 pidx = (va - TEXT_LO) / PAGE;
                textpool.put(&phys, t->prog_name, pidx);
            } else if (p.flags & PTE_COW) {
                phys.unshare((int)p.pfn);
            } else {
                phys.free((int)p.pfn);
            }
        }
    }
    // free the PD tables themselves (host memory, not simulated frames)
}

void Kernel::unmap_text(Task* t) {
    if (!t->prog_name.empty() && t->text_pages) {
        for (u32 i = 0; i < t->text_pages; i++)
            textpool.put(&phys, t->prog_name, i);
        t->text_pages = 0;
    }
}

int Kernel::map_text(Task* t, const std::string& name, const u8* data, u32 len) {
    u32 pages = (len + PAGE - 1) / PAGE;
    for (u32 i = 0; i < pages; i++) {
        int pfn = textpool.get(&phys, name, i, data);
        if (pfn < 0) return -E_NOMEM;
        PTE& p = t->pt.pte(TEXT_LO + i * PAGE);
        p.pfn = (u32)pfn;
        p.flags = PTE_PRESENT | PTE_USER;      // read-only
    }
    t->prog_name = name;
    t->text_pages = pages;
    return 0;
}

// ---------------------------------------------------------------------------
// misc services
// ---------------------------------------------------------------------------
void Kernel::kprint(const std::string& s) {
    if (sink) sink->write(s.data(), s.size());
}

void Kernel::kprint(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    kprint(std::string(buf));
}

void Kernel::panic(const std::string& why) const {
    std::fprintf(stderr, "KERNEL PANIC: %s\n", why.c_str());
    std::fflush(stderr);
    std::abort();
}

s64 Kernel::now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

u32 Kernel::ip_u32(const char* dotted) {
    u32 a = 0;
    const char* p = dotted;
    for (int i = 0; i < 4; i++) {
        u32 v = 0;
        while (*p && *p != '.') { v = v * 10 + (*p - '0'); p++; }
        a = (a << 8) | (v & 0xFF);
        if (*p == '.') p++;
    }
    return a;
}

std::string Kernel::ip_str(u32 ip) {
    char buf[16];
    snprintf(buf, sizeof buf, "%d.%d.%d.%d", (ip >> 24) & 0xFF, (ip >> 16) & 0xFF,
             (ip >> 8) & 0xFF, ip & 0xFF);
    return buf;
}

Task* Kernel::find_by_name(const char* comm) {
    for (auto& tp : tasks)
        if (tp && tp->live() && strncmp(tp->comm, comm, 15) == 0) return tp.get();
    return nullptr;
}

// ---------------------------------------------------------------------------
// TaskPromise::unhandled_exception
// ---------------------------------------------------------------------------
void TaskPromise::unhandled_exception() {
    if (self && self->k) self->k->panic("task threw an exception (user code)");
    else std::abort();
}
