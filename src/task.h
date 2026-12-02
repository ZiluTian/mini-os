// task.h - the Task (PCB) + coroutine machinery.
//
// Each OS process runs as a C++20 coroutine. The kernel is the only driver:
// a task executes user code until it co_awaits a syscall (the "trap into
// kernel mode"), at which point the kernel dispatches the syscall and either
// resumes the task with a result, keeps it running, or blocks it until an
// interrupt/event wakes it. Context switches happen between these steps.
#pragma once
#include "types.h"
#include "memory.h"
#include <coroutine>
#include <string>
#include <vector>
#include <functional>
#include <cstdint>

struct File;      // vfs
class Kernel;
struct Task;     // defined below; TaskPromise carries a back-pointer

struct SResult { s64 i; u8* p; };
// pending-value sentinel: a blocking syscall has no result yet. The kernel
// turns this into -EINTR when a signal interrupts the blocked task, or
// replaces it with the real result when the resource becomes available.
constexpr s64 SC_BLOCKED = -32000;

// The Task whose coroutine code is executing right now (set by the kernel
// before every resume; nullptr outside the run loop). Helper coroutines are
// started while the parent's body is mid-execution, so a helper cannot find
// its owning Task through its own (not-yet-registered) promise: the awaiters
// read this global instead.
extern Task* g_minos_task;

// ---- promise / coroutine handle -------------------------------------------
// Every OS coroutine (the top-level program and the userland "libc" helper
// coroutines) uses this promise. The kernel is the only driver: it always
// resumes the *innermost* suspended coroutine (Task::drive), stores the value
// being delivered in promise().value and calls resume(). When a helper
// completes, the kernel finds its parent through promise().parent, destroys
// the helper's frame and resumes the parent, whose co_await resumes with the
// helper's result (Task::helper_result). The top-level program has no parent:
// when it completes, the kernel reads the exit code and tears the task down.
struct TaskPromise;

// TaskCo is the handle to an OS coroutine. Two properties make the drive
// model work:
//   * it exposes `promise_type`, so ANY function returning TaskCo (whatever
//     its parameters) is a coroutine with TaskPromise; the handle is handed
//     to the caller as soon as initial_suspend suspends;
//   * it is itself awaitable: co_awaiting a TaskCo parks the caller and the
//     kernel drives the awaited coroutine as a "helper" (Task::drive).
struct TaskCo;
inline void task_co_destroy_impl(struct TaskCo*);   // defined after struct Task

struct TaskCo {
    using promise_type = TaskPromise;
    std::coroutine_handle<TaskPromise> h = {};
    Task* own = nullptr;                 // task owning us (set in await_suspend)

    TaskCo() = default;
    TaskCo(std::coroutine_handle<TaskPromise> x) : h(x) {}

    TaskPromise& promise() const { return h.promise(); }
    void resume() { h.resume(); }
    bool done() const { return h.done(); }
    void destroy() { task_co_destroy_impl(this); }   // defined after struct Task
    explicit operator bool() const { return static_cast<bool>(h); }
    bool operator==(const TaskCo& o) const { return h.address() == o.h.address(); }
    bool operator!=(const TaskCo& o) const { return !(*this == o); }

    // awaiter: co_await helperCoro  (defined after struct Task)
    bool await_ready() const noexcept { return false; }  // kernel-driven: always suspend
    bool await_suspend(std::coroutine_handle<TaskPromise> outer) noexcept;
    SResult await_resume() noexcept;
};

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

// ---- the user-mode syscall awaiter -----------------------------------------
struct SyscallAwaiter {
    u32 num; s64 a0, a1, a2, a3; Task* t;
    std::coroutine_handle<TaskPromise> self;   // set in await_suspend

    bool await_ready() noexcept { return false; }
    bool await_suspend(std::coroutine_handle<TaskPromise> h) noexcept;  // defined after Task
    SResult await_resume() noexcept {
        return self.promise().value;  // result the kernel stashed on resume
    }
};

// Userland "libc" functions (u.h) are themselves coroutines that issue
// syscalls. co_awaiting the TaskCo they return chains into the kernel-driven
// suspension (see TaskCo::await_suspend): the awaiting coroutine parks, the
// kernel starts the helper (Task::drive) and drives it through its syscalls.
// When the helper completes, the kernel destroys its frame, stashes its
// result in Task::helper_result and resumes the awaiting coroutine.

namespace os {
    // the fundamental syscall: co_await os::sys(me, NUM, a0..a3)
    inline auto sys(Task* t, u32 num, s64 a0 = 0, s64 a1 = 0, s64 a2 = 0, s64 a3 = 0) {
        return SyscallAwaiter{num, a0, a1, a2, a3, t};
    }

    // convenience wrappers (all return SResult via co_await)
    inline auto read(Task* t, int fd, u32 va, u32 n)   { return sys(t, SYS_READ, fd, va, n); }
    inline auto write(Task* t, int fd, u32 va, u32 n)  { return sys(t, SYS_WRITE, fd, va, n); }
    inline auto open(Task* t, u32 path_va, u32 len, int flags) { return sys(t, SYS_OPENF, path_va, len, flags); }
    inline auto close(Task* t, int fd)                 { return sys(t, SYS_CLOSE, fd); }
    inline auto lseek(Task* t, int fd, s64 off, int w) { return sys(t, SYS_LSEEK, fd, off, w); }
    inline auto pipe(Task* t, u32 fds_va)              { return sys(t, SYS_PIPE, fds_va); }
    inline auto fork(Task* t)                          { return sys(t, SYS_FORK); }
    inline auto execve(Task* t)                        { return sys(t, SYS_EXECVE); }
    inline auto waitpid(Task* t, s64 pid = -1)         { return sys(t, SYS_WAITPID, pid); }
    inline auto exit(Task* t, int code)                { return sys(t, SYS_EXIT, code); }
    inline auto getpid(Task* t)                        { return sys(t, SYS_GETPID); }
    inline auto getppid(Task* t)                       { return sys(t, SYS_GETPPID); }
    inline auto kill(Task* t, int pid, int sig)        { return sys(t, SYS_KILL, pid, sig); }
    inline auto nice(Task* t, int delta)               { return sys(t, SYS_NICE, delta); }
    inline auto mmap(Task* t, u32 len)                 { return sys(t, SYS_MMAP, len); }
    inline auto munmap(Task* t, u32 va, u32 len)       { return sys(t, SYS_MUNMAP, va, len); }
    inline auto yield_(Task* t)                        { return sys(t, SYS_YIELD); }
    inline auto nanosleep(Task* t, u32 ms)             { return sys(t, SYS_NANOSLEEP, ms); }
    inline auto gettime(Task* t)                       { return sys(t, SYS_GETTIME); }
    inline auto mkdir(Task* t, u32 p, u32 l)           { return sys(t, SYS_MKDIR, p, l); }
    inline auto rmdir(Task* t, u32 p, u32 l)           { return sys(t, SYS_RMDIR, p, l); }
    inline auto unlink(Task* t, u32 p, u32 l)          { return sys(t, SYS_UNLINK, p, l); }
    inline auto rename(Task* t, u32 o, u32 ol, u32 n, u32 nl) { return sys(t, SYS_RENAME, o, ol, n, nl); }
    inline auto stat(Task* t, u32 p, u32 l, u32 va)    { return sys(t, SYS_STAT, p, l, va); }
    inline auto getcwd(Task* t, u32 va, u32 n)         { return sys(t, SYS_GETCWD, va, n); }
    inline auto chdir(Task* t, u32 p, u32 l)           { return sys(t, SYS_CHDIR, p, l); }
    inline auto readdir(Task* t, int fd, u32 va, u32 n) { return sys(t, SYS_READDIR, fd, va, n); }
    inline auto uname(Task* t, u32 va, u32 n)          { return sys(t, SYS_UNAME, va, n); }
    inline auto socket(Task* t, int type, u16 port)    { return sys(t, SYS_SOCKET, type, port); }
    inline auto bind(Task* t, int fd, u16 port)        { return sys(t, SYS_BIND, fd, port); }
    inline auto listen(Task* t, int fd)                { return sys(t, SYS_LISTEN, fd); }
    inline auto accept(Task* t, int fd)                { return sys(t, SYS_ACCEPT, fd); }
    inline auto connect(Task* t, int fd, u32 ip, u16 port) { return sys(t, SYS_CONNECT, fd, ip, port); }
    inline auto send(Task* t, int fd, u32 va, u32 n)   { return sys(t, SYS_SEND, fd, va, n); }
    inline auto recv(Task* t, int fd, u32 va, u32 n)   { return sys(t, SYS_RECV, fd, va, n); }
    inline auto ping(Task* t, u32 ip)                  { return sys(t, SYS_PING, ip); }
    inline auto resolve(Task* t, u32 p, u32 l)         { return sys(t, SYS_RESOLVE, p, l); }
    inline auto signal(Task* t, int sig, s64 handler)  { return sys(t, SYS_SIGNAL, sig, handler); }
    inline auto netinfo(Task* t, u32 va, u32 n)        { return sys(t, SYS_NETINFO, va, n); }
    inline auto ps(Task* t, u32 va, u32 n)             { return sys(t, SYS_PS, va, n); }
    inline auto meminfo(Task* t, u32 va, u32 n)        { return sys(t, SYS_MEMINFO, va, n); }
    // forkprep stages the child's exec + optional fd redirection.
    // in/out: fd in the (copied) child table to become fd 0 / fd 1; -1 = keep.
    // They are packed into the 4th syscall argument (16 bits for the argv
    // length + 6 bits per fd, fd -1 encoded as 0).
    inline auto forkprep(Task* t, u32 p, u32 pl, u32 a, u32 al,
                         int in = -1, int out = -1) {
        s64 packed = (s64)al | ((s64)(in + 1) << 16) | ((s64)(out + 1) << 24);
        return sys(t, SYS_FORKPREP, p, pl, a, packed);
    }
    inline auto setchild(Task* t, s64 fn)              { return sys(t, SYS_SET_CHILD, fn); }
    inline auto dup2(Task* t, int a, int b)            { return sys(t, SYS_DUP2, a, b); }
    inline auto putstr(Task* t, s64 src, u32 len)      { return sys(t, SYS_PUTSTR, src, len); }
    // copy a host buffer into user memory / out of it (pointer-argument syscalls)
    inline auto copyin(Task* t, s64 host, u32 len, u32 dst) { return sys(t, SYS_COPYIN, host, len, dst); }
    inline auto copyout(Task* t, u32 src, u32 len, s64 host) { return sys(t, SYS_COPYOUT, src, len, host); }
}

// ---- the Task: process control block + coroutine frame ----------------------
struct Task {
    // identity / scheduling
    u32 pid = 0, ppid = 0;
    TaskState state = TASK_NEW;
    int prio = 10;
    int slice = QUANTA;
    char comm[16] = "init";
    int exit_code = 0;
    bool exited = false;
    u64 ticks_used = 0;

    // address space
    PageTable pt;
    u32 heap_brk = HEAP_LO;      // next free heap VA
    std::string prog_name;       // identity of the mapped text segment
    u32 text_pages = 0;

    // files / cwd
    File* fd[MAXFD] = {0};
    u32 cwd = 1;                 // root inode (of rootfs, or of tmpfs if cwd_in_tmp)
    bool cwd_in_tmp = false;     // cwd refers to the tmpfs inode table

    // userland scratch buffer (staged via mmap, reused by the libc helpers)
    u32 scratch_va = 0, scratch_len = 0;

    // shell: live job pids (fg: target of Ctrl+C / SIGINT; bg: 'cmd &' jobs)
    std::vector<u32> fg_jobs, bg_jobs;

    // signals
    std::vector<int> pending_sig;
    int sig_action[NSIG + 1];

    // fork/exec staging
    std::function<TaskCo(Task*)> child_entry;  // custom child coroutine (policy)
    bool exec_requested = false;
    std::string exec_path;
    std::vector<std::string> exec_argv;
    int exec_in = -1, exec_out = -1;   // child: dup2 these fds onto 0/1 before exec

    // coroutine machinery
    TaskCo co;                 // the top-level program coroutine
    TaskCo exec_co;            // coroutine to install (execve)
    TaskCo drive;              // innermost suspended coroutine the kernel resumes
    bool sc_pending = false;   // a syscall is waiting for dispatch
    SResult helper_result{};   // result of the last completed helper
    std::vector<TaskCo> helpers; // live helper frames (destroyed on exec/exit)
    SResult pending{};         // value for the next resume
    u32 cur_syscall = 0;
    s64 sc_a[4] = {0, 0, 0, 0};

    // blocking state
    int block_reason = BLK_NONE;
    u64 block_key = 0;           // pointer/id of the waited resource
    // a blocked read/recv/write keeps its parameters so the kernel can re-run
    // the vop on behalf of the task when the resource becomes available
    File* blk_file = nullptr;
    va_t blk_buf = 0;
    u32 blk_n = 0;
    bool blk_write = false;

    // argv storage (kernel-side)
    std::vector<std::string> argv_store;
    std::vector<const char*> argv_ptr;
    int argc = 0;

    Kernel* k = nullptr;         // back-pointer (kernel callbacks need it)

    Task() { for (int i = 0; i < NSIG + 1; i++) sig_action[i] = -1; }
    const char* argv(int i) const { return i < argc ? argv_ptr[i] : nullptr; }
    bool live() const { return state != TASK_DEAD && state != TASK_ZOMBIE; }
};

// default entry for a forked child with no custom child_entry:
// exec the staged program (shell fork+exec idiom), else exit 127.
TaskCo kernel_fork_entry(Task* me);

inline void task_co_destroy_impl(TaskCo* tc) {
    if (!tc->h) return;
    tc->h.destroy();
}

// ---- awaiter bodies (need the complete Task type) --------------------------
inline bool SyscallAwaiter::await_suspend(std::coroutine_handle<TaskPromise> h) noexcept {
    self = h;
    h.promise().self = t;           // register the owning task (helper or program)
    t->cur_syscall = num;
    t->sc_a[0] = a0; t->sc_a[1] = a1; t->sc_a[2] = a2; t->sc_a[3] = a3;
    t->drive = TaskCo(h);         // innermost suspended coroutine
    t->sc_pending = true;         // the kernel must dispatch this syscall
    return true;                  // suspend; the kernel takes over
}

inline bool TaskCo::await_suspend(std::coroutine_handle<TaskPromise> outer) noexcept {
    h.promise().parent = TaskCo(outer);
    h.promise().self = g_minos_task;      // the task whose body co_awaited us
    own = g_minos_task;
    own->drive = *this;                   // kernel starts the helper next step
    own->helpers.push_back(*this);
    return true;                          // caller parks; the kernel drives the helper
}

inline SResult TaskCo::await_resume() noexcept {
    return own->helper_result;      // stashed by the kernel at helper completion
}
