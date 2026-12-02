// uio.h - user-space I/O helpers. User VAs are translated page by page so a
// buffer may span several (non-contiguous) physical frames.
// Include AFTER kernel.h (needs the complete Kernel type).
#pragma once
#include <cstring>

inline bool cp_to_user(Kernel* k, Task* t, va_t va, const u8* src, u32 n) {
    u32 done = 0;
    while (done < n) {
        va_t page = va & ~(va_t)(PAGE - 1);
        u32 room = (u32)page + PAGE - va;
        u32 c = (n - done < room) ? n - done : room;
        u8* host = k->mmu_touch(t, va, c, true);
        if (!host) return false;
        memcpy(host + (va - page), src + done, c);
        done += c;
        va += c;
    }
    return true;
}

inline bool cp_from_user(Kernel* k, Task* t, va_t va, u8* dst, u32 n) {
    u32 done = 0;
    while (done < n) {
        va_t page = va & ~(va_t)(PAGE - 1);
        u32 room = (u32)page + PAGE - va;
        u32 c = (n - done < room) ? n - done : room;
        u8* host = k->mmu_touch(t, va, c, false);
        if (!host) return false;
        memcpy(dst + done, host + (va - page), c);
        done += c;
        va += c;
    }
    return true;
}

// a NUL-terminated string from user memory (or "" on failure)
inline std::string user_cstr(Kernel* k, Task* t, va_t va, u32 len) {
    if (len == 0 || len > 4096) return std::string();
    std::string s(len, '\0');
    if (!cp_from_user(k, t, va, (u8*)s.data(), len)) return std::string();
    size_t nl = s.find('\0');
    if (nl != std::string::npos) s.resize(nl);
    return s;
}
