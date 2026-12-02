// kernel.h - the Kernel: run loop, interrupts, MMU, process control, syscalls
#pragma once
#include "types.h"
#include "memory.h"
#include "task.h"
#include "fs.h"
#include "net.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// console output sink (host terminal or in-memory for tests)
// ---------------------------------------------------------------------------
struct ConsoleSink {
    virtual ~ConsoleSink() = default;
    virtual void write(const char* s, size_t n) = 0;
};
struct HostSink : ConsoleSink {
    void write(const char* s, size_t n) override;
};
struct MemSink : ConsoleSink {
    std::string buf;
    void write(const char* s, size_t n) override { buf.append(s, n); }
};

// ---------------------------------------------------------------------------
// Console device driver (/dev/console): input ring + tty echo
// ---------------------------------------------------------------------------
struct ConsoleDev : Device {
    ConsoleDev() { dev_id = 1; }
    Kernel* k = nullptr;
    std::deque<u8> in;
    bool eof = false;
    Task* rd_wait = nullptr;

    s64 read(File* f, Task* t, u8* buf, u32 n) override;
    s64 write(File* f, Task* t, const u8* buf, u32 n) override;
    void close(File* f) override;

    void key(const std::string& bytes);      // from the keyboard driver
    void mark_eof();
};

// ---------------------------------------------------------------------------
// Pipe device (POSIX pipe)
// ---------------------------------------------------------------------------
struct PipeDev : Device {
    PipeDev() { dev_id = 0; }
    std::vector<u8> buf;
    static constexpr u32 CAP = 64 * 1024;
    Task* rd_wait = nullptr;
    Task* wr_wait = nullptr;
    bool rd_closed = false;
    bool wr_closed = false;

    s64 read(File* f, Task* t, u8* buf, u32 n) override;
    s64 write(File* f, Task* t, const u8* buf, u32 n) override;
    void close(File* f) override;            // f->extra: 0 = read end, 1 = write end
};

// ---------------------------------------------------------------------------
// Program registry: "binaries" linked into the OS image
// ---------------------------------------------------------------------------
struct Program {
    const char* name;
    const char* desc;
    TaskCo (*entry)(Task*, int, const char**);
};
extern std::vector<Program> g_programs;
const Program* find_program(const char* name);
TaskCo program_entry(const char* name, Task* me, int argc, const char** argv); // for execve
TaskCo make_task_co(const Program* p, Task* me, int argc, const char** argv);

// global "current tick" seam (set by the Kernel; fs uses it for atime/mtime)
extern u64* g_minos_tick_ptr;

// signal handler registry: functions the kernel invokes on behalf of user handlers
using SigHandlerFn = void (*)(Task*);

// VFS vtables (defined in syscall.cpp)
extern const File::VOps FS_VOPS;
extern const File::VOps DEV_VOPS;
extern const File::VOps SOCK_VOPS;

// ---------------------------------------------------------------------------
// Kernel
// ---------------------------------------------------------------------------
class Kernel {
public:
    struct Options {
        std::string disk_dir  = "disk";
        std::string disk_path = "disk/disk.img";
        ConsoleSink* sink = nullptr;          // null -> host terminal
        bool hw_threads = true;               // real timer + keyboard threads
        std::vector<std::string> input;      // pre-injected script lines (tests)
        std::string input_file;              // typed-in script (demo)
        u64 max_ticks = 0;                   // watchdog, 0 = off
        bool quiet = false;
    };

    explicit Kernel(Options opt);
    ~Kernel();

    int boot();                    // 0 on success
    void run();                    // main loop until halt
    void halt();                   // request power-off
    bool halted() const { return halted_; }
    u64 ticks() const { return tick_; }
    u64 ctx_switches() const { return ctx_sw; }
    Task* task(u32 pid);
    Task* current_task() const { return current_; }
    // how many tasks are still alive (not DEAD/ZOMBIE)
    size_t live_tasks() const {
        size_t n = 0;
        for (auto& tp : tasks) if (tp && tp->live()) n++;
        return n;
    }

    // IRQ injection (tests / demo; also used by the hw threads)
    void inject_tick();
    void inject_key(const std::string& bytes);

    // kernel services (usable from signal handlers & kernel callbacks)
    void kprint(const std::string& s);   // verbatim
    void kprint(const char* fmt, ...);   // printf-style
    Task* find_by_name(const char* comm);
    void kill_task(Task* victim, int sig);
    s64  now_ms();
    u32  ip_u32(const char* dotted);
    std::string ip_str(u32 ip);
    SResult call_syscall(Task* t, u32 num, s64 a0 = 0, s64 a1 = 0, s64 a2 = 0, s64 a3 = 0);
    void panic(const std::string& why) const;

    // wake a blocked task (device drivers / network stack call this)
    void wake_task(Task* t);
    // open a character device file (console=1, null=2)
    File* open_dev(u32 dev_id, int flags);
    // interactive keyboard thread (host _getch -> inject_key)
    void interactive_keyboard();

    // ---- subsystems (public for tests / userland-adjacent code) ----
    Options opt;
    PhysMem phys;
    KHeap   kheap;
    TextPool textpool;
    UnixFs  rootfs;
    UnixFs  tmpfs;
    ConsoleDev console;
    PipeDev* make_pipe();
    int  alloc_fd(Task* t);
    Device* device(u32 id);
    Nic nic0;                       // our NIC  (192.168.1.1)
    Nic nic1;                       // remote host NIC (192.168.1.2)
    VirtualCable cable;
    NetStack net;
    RemoteHost remote;

    std::vector<std::function<void(Task*)>> handlers;  // signal handler registry

    u64 ctx_sw = 0;
    u32 pids_total = 0;

    // mmu (public: uio.h copies user buffers through it)
    u8* mmu_touch(Task* t, va_t va, u32 len, bool write);

    // socket data path (shared by SOCK_VOPS and the send/recv syscalls)
    s64 do_send(Task* t, Socket* s, const u8* data, u32 n);
    s64 do_recv(Task* t, Socket* s, u8* buf, u32 n);

private:
    std::unique_ptr<ConsoleSink> owned_sink;
    ConsoleSink* sink;

    // task table
    std::vector<std::unique_ptr<Task>> tasks;
    std::array<std::deque<Task*>, NPRIORITY> ready;
    Task* current_ = nullptr;
    u32 next_pid = 1;
    u32 ephemeral_port = 1024;

    u64 tick_ = 0;
    bool running_ = false;
    bool halted_ = false;
    u64 quiet_ = 0;              // non-hw mode: ticks with no input progress

    // irq machinery
    struct Irq { enum Type { TICK, KEY, HALT } type; std::string key; };
    std::deque<Irq> irqs_;
    std::mutex irq_mu_;
    std::condition_variable irq_cv_;
    std::thread timer_thr_;
    std::thread kb_thr_;
    bool input_done_ = false;

    // internal
    void service_irqs();
    void on_tick();
    void on_key(const std::string& bytes);
    void on_net_frame(Nic* nic, const EtherFrame& f);
    Task* next_task();
    Task* alloc_task();
    void deliver_signals(Task* t);
    void task_terminate(Task* t, int code);
    void reap_zombies();
    void wake_blocked(Task* t);
    void shutdown_all();
    void populate_bin();

    void page_fault(Task* t, va_t va, bool write);
    void release_task_pages(Task* t);
    void unmap_text(Task* t);
    int  map_text(Task* t, const std::string& name, const u8* data, u32 len);

    // process control
    Task* do_fork(Task* parent);
    int   do_execve(Task* t);
    s64   sc_waitpid_collect(Task* parent, s64 want);
    int   do_kill(Task* victim, int sig);
    // drop device/socket/ping waiters that reference t (call while the task's
    // state + block_key are still meaningful)
    void  clear_waiters(Task* t);

    // syscall implementations (args in t->sc_a)
    SResult dispatch(Task* t);
    SResult sc_read(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_write(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_open(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_close(Task* t, s64 a0, s64, s64, s64);
    SResult sc_lseek(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_pipe(Task* t, s64 a0, s64, s64, s64);
    SResult sc_fork(Task* t, s64, s64, s64, s64);
    SResult sc_execve(Task* t, s64, s64, s64, s64);
    SResult sc_waitpid(Task* t, s64 a0, s64, s64, s64);
    SResult sc_exit(Task* t, s64 a0, s64, s64, s64);
    SResult sc_getpid(Task* t, s64, s64, s64, s64);
    SResult sc_getppid(Task* t, s64, s64, s64, s64);
    SResult sc_kill(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_nice(Task* t, s64 a0, s64, s64, s64);
    SResult sc_mmap(Task* t, s64 a0, s64, s64, s64);
    SResult sc_munmap(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_yield(Task* t, s64, s64, s64, s64);
    SResult sc_nanosleep(Task* t, s64 a0, s64, s64, s64);
    SResult sc_gettime(Task* t, s64, s64, s64, s64);
    SResult sc_mkdir(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_rmdir(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_unlink(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_rename(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_stat(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_getcwd(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_chdir(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_readdir(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_uname(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_socket(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_bind(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_listen(Task* t, s64 a0, s64, s64, s64);
    SResult sc_accept(Task* t, s64 a0, s64, s64, s64);
    SResult sc_connect(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_send(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_recv(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_ping(Task* t, s64 a0, s64, s64, s64);
    SResult sc_resolve(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_signal(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_netinfo(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_ps(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_meminfo(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_forkprep(Task* t, s64 a0, s64 a1, s64 a2, s64 a3);
    SResult sc_setchild(Task* t, s64 a0, s64, s64, s64);
    SResult sc_dup2(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_putstr(Task* t, s64 a0, s64 a1, s64, s64);
    SResult sc_copyin(Task* t, s64 a0, s64 a1, s64 a2, s64);
    SResult sc_copyout(Task* t, s64 a0, s64 a1, s64 a2, s64);
};
