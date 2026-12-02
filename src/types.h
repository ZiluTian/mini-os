// types.h - fundamental types and machine constants for Mini-OS
#pragma once
#include <cstdint>
#include <cstddef>

using u8   = uint8_t;
using u16  = uint16_t;
using u32  = uint32_t;
using u64  = uint64_t;
using s8   = int8_t;
using s16  = int16_t;
using s32  = int32_t;
using s64  = int64_t;

using va_t = u32;   // virtual address (32-bit user address space)

// ---- simulated machine geometry -------------------------------------------
constexpr u32  PAGE      = 4096;            // page size
constexpr int  NPAGES    = 8192;            // 32 MB of physical frames
constexpr u32  PHYS_BYTES= NPAGES * PAGE;

// per-process user address space layout (32-bit, 4 GB)
constexpr u32  TEXT_LO   = 0x00400000;      // program text/rodata (read-only, shared)
constexpr u32  TEXT_MAX  = 0x00800000;
constexpr u32  HEAP_LO   = 0x01000000;      // brk heap grows up
constexpr u32  HEAP_MAX  = 0x02000000;      // 16 MB max heap
constexpr u32  STACK_TOP = 0x04000000;      // stack grows down from here
constexpr u32  STACK_FLOOR = 0x03C00000;    // 2 MB stack window

constexpr int  MAXFD     = 32;              // open files per process
constexpr int  NPRIORITY = 16;              // priority levels 0..15 (15 = highest)
constexpr int  QUANTA    = 8;               // scheduler slice (kernel entries per quantum)
constexpr int  NSIG      = 32;

// PTE flag bits
constexpr u32 PTE_PRESENT = 1u << 0;
constexpr u32 PTE_WRITE   = 1u << 1;
constexpr u32 PTE_USER    = 1u << 2;
constexpr u32 PTE_COW     = 1u << 3;

// ---- signals ---------------------------------------------------------------
enum Sig : int {
    SIGHUP = 1, SIGINT = 2, SIGQUIT = 3, SIGILL = 4, SIGTRAP = 5,
    SIGIOT = 6, SIGBUS = 7, SIGFPE = 8, SIGKILL = 9, SIGUSR1 = 10,
    SIGSEGV = 11, SIGUSR2 = 12, SIGPIPE = 13, SIGALRM = 14, SIGTERM = 15,
    SIGCHLD = 17, SIGCONT = 18, SIGSTOP = 19, SIGTSTP = 20,
};

// process states
enum TaskState : int {
    TASK_NEW = 0, TASK_READY, TASK_RUNNING, TASK_BLOCKED, TASK_ZOMBIE, TASK_DEAD
};

// task block reasons
enum BlockReason : int {
    BLK_NONE = 0, BLK_CONSOLE, BLK_PIPE_RD, BLK_PIPE_WR, BLK_WAITPID,
    BLK_SOCKET, BLK_ACCEPT, BLK_CONNECT, BLK_NAP, BLK_ARP, BLK_PING
};

// ---- syscall numbers (the ABI between userland and kernel) ------------------
enum Sysnum : u32 {
    SYS_READ = 1, SYS_WRITE, SYS_OPENF, SYS_CLOSE, SYS_LSEEK, SYS_PIPE, SYS_FORK,
    SYS_EXECVE, SYS_WAITPID, SYS_EXIT, SYS_GETPID, SYS_GETPPID, SYS_KILL,
    SYS_NICE, SYS_MMAP, SYS_MUNMAP, SYS_YIELD, SYS_NANOSLEEP, SYS_GETTIME,
    SYS_MKDIR, SYS_RMDIR, SYS_UNLINK, SYS_RENAME, SYS_STAT, SYS_GETCWD,
    SYS_CHDIR, SYS_READDIR, SYS_UNAME, SYS_SOCKET, SYS_BIND, SYS_LISTEN,
    SYS_ACCEPT, SYS_CONNECT, SYS_SEND, SYS_RECV, SYS_PING, SYS_RESOLVE,
    SYS_SIGNAL, SYS_NETINFO, SYS_PS, SYS_MEMINFO, SYS_FORKPREP,
    SYS_SET_CHILD, SYS_DUP2, SYS_PUTSTR, SYS_COPYIN, SYS_COPYOUT,
    SYS_MAX
};

// ---- errnos (returned as negative values) -----------------------------------
enum Errno : int {
    E_OK = 0, E_PERM = 1, E_NOENT = 2, E_INTR = 4, E_IO = 5, E_NOEXEC = 8, E_BADF = 9,
    E_NOMEM = 12, E_ACCES = 13, E_EXIST = 17, E_NOTDIR = 20, E_ISDIR = 21,
    E_NOSPC = 28, E_ROFS = 30, E_PIPE = 32, E_NOSYS = 38, E_ADDRINUSE = 98,
    E_TIMEDOUT = 110, E_CONNREFUSED = 111, E_NOTCONN = 113
};

// ---- info blocks copied to user memory (ps / uname / meminfo / netstat) ----
struct PsInfo {
    u32 pid, ppid;
    int  prio;
    char comm[16];
    char state;            // 'R' ready, 'r' running, 'S' blocked, 'Z' zombie
    u64  ticks_used;
    u32  pages;
};

struct UnameInfo {
    char  os[32];
    char  release[16];
    char  machine[16];
    u64   uptime_ticks;
    u32   npages;
    u32   used_pages;
};

struct MemInfo {
    u32  total_pages;
    u32  used_pages;
    u32  free_pages;
    u32  cow_frames;       // physically shared (refcount > 1) frames
    u32  text_pool_pages;  // refcounted shared text pages
    u64  kheap_allocs;
};

struct NetInfo {
    u32  ip;
    char mac[18];
    u64  tx_frames, rx_frames, tx_bytes, rx_bytes;   // NIC counters
    u64  seg_tx, seg_rx, retrans, dropped;           // L4 counters
    u32  sockets, conns, arp_entries;
    u32  icmp_replies, udp_echoes, http_hits;        // remote-host counters
};

// socket types / states
enum : int { SOCK_STREAM = 1, SOCK_DGRAM = 2 };
