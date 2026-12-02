// memory.cpp
#include "memory.h"
#include <cstring>
#ifdef _MSC_VER
#include <intrin.h>
static inline int pop64(u64 x) { return (int)_mm_popcnt_u64(x); }
#else
static inline int pop64(u64 x) { return __builtin_popcountll(x); }
#endif

// ---------------- PhysMem ----------------
int PhysMem::alloc() {
    for (size_t i = 0; i < NPAGES; i++) {
        size_t w = i >> 6, b = (size_t)(i & 63);
        if (!(used[w] & (1ull << b))) {
            used[w] |= (1ull << b);
            refcnt[i] = 1;
            return (int)i;
        }
    }
    return -1;
}

void PhysMem::free(int pfn) {
    if (pfn < 0 || pfn >= NPAGES) return;
    refcnt[pfn] = 0;
    used[pfn >> 6] &= ~(1ull << (pfn & 63));
}

void PhysMem::unshare(int pfn) {
    if (refcnt[pfn] > 0) refcnt[pfn]--;
    if (refcnt[pfn] == 0) free(pfn);
}

int PhysMem::free_frames() const {
    int n = 0;
    for (auto w : used) n += pop64(~w);
    // clear the bits past NPAGES in the last word
    int pad = 64 - (NPAGES % 64);
    if (pad != 64) n -= pop64(~used.back() & ((1ull << pad) - 1));
    return n;
}

// ---------------- PageTable ----------------
void PageTable::clear() {
    for (auto& t : pd) t.reset();
}

void PageTable::clone_from(const PageTable& o) {
    for (auto& t : pd) t.reset();
    for (int i = 0; i < PD_ENTRIES; i++)
        if (o.pd[i]) pd[i] = std::make_unique<PtTable>(*o.pd[i]);
}

// ---------------- KHeap ----------------
u8* KHeap::alloc(u32 n) {
    n = (n + 7) & ~7u;
    if (n >= KHEAP_BYTES - HDR) return nullptr;
    u8* p = base;                             // walk block headers from start
    while (p < base + KHEAP_BYTES - HDR) {
        u32 sz = block_size(p);
        if (sz == 0 || sz >= KHEAP_BYTES) break;  // corrupt guard
        if (is_free(p) && sz >= n) {
            if (sz >= n + HDR + 8) {           // split
                u8* q = p + HDR + n;
                write_hdr(q, sz - n - HDR, true);
                write_hdr(p, n, false);
            } else {
                write_hdr(p, sz, false);
            }
            allocs_++;
            return p + HDR;
        }
        p += sz + HDR;
    }
    return nullptr;
}

void KHeap::release(u8* p) {
    if (!p || p < base || p >= base + KHEAP_BYTES) return;
    u8* h = p - HDR;
    if (h < base) return;
    if (!is_free(h)) {
        // coalesce forward
        u8* n = h + HDR + block_size(h);
        if (n < base + KHEAP_BYTES - HDR && is_free(n)) {
            u32 nsz = block_size(n) + HDR + block_size(h);
            write_hdr(n, 0, false);
            write_hdr(h, nsz, true);
        } else {
            write_hdr(h, block_size(h), true);
        }
    }
}

// ---------------- TextPool ----------------
u64 hash_str(const std::string& s) {
    u64 h = 1469598103934665603ull;
    for (char c : s) { h ^= (u8)c; h *= 1099511628211ull; }
    return h;
}

static u64 page_key(const std::string& name, u32 page_idx) {
    return hash_str(name) * 0x9E3779B97F4A7C15ull + page_idx;
}

int TextPool::get(PhysMem* phys, const std::string& name, u32 page_idx, const u8* src) {
    u64 key = page_key(name, page_idx);
    auto it = pages.find(key);
    if (it != pages.end()) { it->second.refcnt++; return it->second.pfn; }
    int pfn = phys->alloc();
    if (pfn < 0) return -1;
    u8* dst = phys->ptr(pfn);
    if (src) memcpy(dst, src + (size_t)page_idx * PAGE, PAGE);
    else     memset(dst, 0, PAGE);
    pages[key] = {pfn, 1};
    return pfn;
}

void TextPool::put(PhysMem* phys, const std::string& name, u32 page_idx) {
    u64 key = page_key(name, page_idx);
    auto it = pages.find(key);
    if (it == pages.end()) return;
    if (--it->second.refcnt == 0) {
        phys->free(it->second.pfn);
        pages.erase(it);
    }
}
