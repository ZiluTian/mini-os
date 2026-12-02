// u.h - the userland "libc": helper coroutines built on the raw os:: syscalls.
//
// Programs co_await these instead of the bare os:: calls. Everything that
// touches user memory goes through the MMU (scratch buffer in the brk heap,
// copies in/out of it), exactly the way a real user process would.
#pragma once
#include "kernel.h"
#include <cstring>
#include <string>

namespace u {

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

// Copy a host string into user memory (scratch) and return its VA.
// NUL-terminated. Returns 0 on OOM.
inline TaskCo strva(Task* me, const char* s) {
    u32 n = (u32)strlen(s) + 1;
    SResult sv = co_await scratch(me, n);
    if (sv.i == 0) co_return SResult{0, nullptr};
    co_await os::copyin(me, (s64)s, n, (u32)sv.i);
    co_return SResult{(s64)me->scratch_va, nullptr};
}

// Open `path` (a host string) with the given flags; returns the fd or -errno.
inline TaskCo openf(Task* me, const char* path, int flags) {
    SResult sv = co_await strva(me, path);
    if (sv.i == 0) co_return SResult{-(s64)E_NOMEM, nullptr};
    SResult r = co_await os::open(me, (u32)sv.i, (u32)strlen(path) + 1, flags);
    co_return r;
}

inline TaskCo closef(Task* me, int fd) {
    co_return co_await os::close(me, fd);
}

// Write a host string to fd 1 (stdout, or wherever the shell redirected it).
inline TaskCo wfd(Task* me, int fd, const char* s) {
    u32 n = (u32)strlen(s);
    if (n == 0) co_return SResult{0, nullptr};
    SResult sv = co_await scratch(me, n);
    if (sv.i == 0) co_return SResult{-(s64)E_NOMEM, nullptr};
    co_await os::copyin(me, (s64)s, n, (u32)sv.i);
    s64 done = 0;
    while (done < (s64)n) {
        SResult r = co_await os::write(me, fd, (u32)sv.i + (u32)done, (u32)(n - (u32)done));
        if (r.i < 0) co_return SResult{r.i, nullptr};
        done += r.i;
    }
    co_return SResult{done, nullptr};
}

inline TaskCo w(Task* me, const char* s) {
    co_return co_await wfd(me, 1, s);
}

// Write s + '\n' to fd 1.
inline TaskCo puts(Task* me, const char* s) {
    co_await w(me, s);
    co_await w(me, "\n");
    co_return SResult{0, nullptr};
}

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

// Read everything from fd into a host string (chunked, bounded by cap).
inline TaskCo read_all(Task* me, int fd, std::string& out, u32 cap = 0x100000) {
    SResult sv = co_await scratch(me, 4096);
    if (sv.i == 0) co_return SResult{-(s64)E_NOMEM, nullptr};
    u32 va = (u32)sv.i;
    for (;;) {
        if (out.size() >= cap) break;
        SResult r = co_await os::read(me, fd, va, 4096);
        if (r.i < 0) co_return SResult{r.i, nullptr};
        u32 n = (u32)r.i;
        if (n == 0) break;
        char chunk[4096];
        co_await os::copyout(me, va, n, (s64)chunk);
        out.append(chunk, n);
    }
    co_return SResult{(s64)out.size(), nullptr};
}

// Open + read + close a file into a host string.
inline TaskCo file_read(Task* me, const char* path, std::string& out) {
    SResult o = co_await openf(me, path, O_RDONLY);
    if (o.i < 0) co_return o;
    SResult r = co_await read_all(me, (int)o.i, out);
    co_await closef(me, (int)o.i);
    co_return r;
}

// Write a host string to a file (creates or truncates).
inline TaskCo file_write(Task* me, const char* path, const char* data, u32 len) {
    SResult o = co_await openf(me, path, O_WRONLY | O_CREAT | O_TRUNC);
    if (o.i < 0) co_return o;
    int fd = (int)o.i;
    SResult sv = co_await scratch(me, len ? len : 1);
    if (sv.i == 0) { co_await closef(me, fd); co_return SResult{-(s64)E_NOMEM, nullptr}; }
    co_await os::copyin(me, (s64)data, len, (u32)sv.i);
    s64 done = 0;
    while (done < (s64)len) {
        SResult r = co_await os::write(me, fd, (u32)sv.i + (u32)done, (u32)(len - (u32)done));
        if (r.i < 0) break;
        done += r.i;
    }
    co_await closef(me, fd);
    co_return SResult{done, nullptr};
}

}   // namespace u
