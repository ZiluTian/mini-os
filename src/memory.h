// memory.h - physical memory, page tables (MMU), kernel heap, shared text pool
#pragma once
#include "types.h"
#include <vector>
#include <array>
#include <memory>
#include <map>
#include <string>

// ---------------------------------------------------------------------------
// PhysMem: the physical frame pool (32 MB), bitmap first-fit allocator.
// refcnt[pfn] = number of page-table entries currently sharing the frame
//               (1 = exclusive, >1 = COW-shared).
// ---------------------------------------------------------------------------
class PhysMem {
public:
    PhysMem() : ram(PHYS_BYTES), used((NPAGES + 63) / 64, 0), refcnt(NPAGES, 0) {}

    int alloc();                 // pfn or -1 (OOM)
    void free(int pfn);          // unconditionally mark free (refcnt must be 0)
    void share(int pfn)  { refcnt[pfn]++; }
    void unshare(int pfn);      // decrement; caller frees when it reaches 0
    u8*  ptr(int pfn) { return ram.data() + (size_t)pfn * PAGE; }
    int  free_frames() const;
    u32  used_bytes() const { return (u32)(NPAGES - free_frames()) * PAGE; }

    // exposed for the MMU's COW path (kernel.cpp) and tests
    std::vector<u8>   ram;
    std::vector<u64>  used;
    std::vector<u8>   refcnt;
};

// ---------------------------------------------------------------------------
// PTE / PageTable: two-level table (10-bit PD index, 10-bit PTE index,
// 12-bit offset) -> 4 GB of virtual address space per process.
// ---------------------------------------------------------------------------
struct PTE {
    u32 pfn;
    u32 flags;
    bool present() const { return flags & PTE_PRESENT; }
};

class PageTable {
public:
    static constexpr int PD_ENTRIES = 1024;   // 4 MB regions
    static constexpr int PT_ENTRIES = 1024;   // pages per region

    struct PtTable {
        PTE e[PT_ENTRIES];
        PtTable() { for (int i = 0; i < PT_ENTRIES; i++) e[i].pfn = 0, e[i].flags = 0; }
    };

    PageTable() = default;
    // deep-copy the table structure + PTEs (frames are shared by the caller)
    void clone_from(const PageTable& o);

    PTE& pte(va_t va) {
        int di = (va >> 12) / PT_ENTRIES;      // top 10 bits
        int ti = (va >> 12) % PT_ENTRIES;     // next 10 bits
        if (!pd[di]) pd[di] = std::make_unique<PtTable>();
        return pd[di]->e[ti];
    }
    bool present(va_t va) const {
        int di = (va >> 12) / PT_ENTRIES;
        if (di >= PD_ENTRIES || !pd[di]) return false;
        int ti = (va >> 12) % PT_ENTRIES;
        return pd[di]->e[ti].present();
    }
    u32 mapped_bytes() const {
        u32 n = 0;
        for (auto& t : pd) if (t)
            for (auto& p : t->e) if (p.present()) n++;
        return n * PAGE;
    }
    // unmap every page, releasing frames through `freelist` (a callback is used
    // to keep PageTable free of kernel dependencies)
    void clear();

    // public: fork (process.cpp) and task teardown (kernel.cpp) walk it
    std::array<std::unique_ptr<PtTable>, PD_ENTRIES> pd;
};

// ---------------------------------------------------------------------------
// KHeap: kernel heap - first-fit with coalescing over a 2 MB region.
// All kernel-side dynamic memory (network buffers, socket buffers, block
// cache) comes from here, mirroring a real OS kernel heap.
// ---------------------------------------------------------------------------
class KHeap {
public:
    static constexpr size_t KHEAP_BYTES = 2 * 1024 * 1024;
    KHeap() : base(new u8[KHEAP_BYTES]) {
        memset(base, 0, KHEAP_BYTES);
        write_hdr(base, KHEAP_BYTES - HDR, true);
    }
    ~KHeap() { delete[] base; }

    u8* alloc(u32 n);           // nullptr on OOM
    void release(u8* p);
    u32 total_allocs() const { return allocs_; }

private:
    static constexpr size_t HDR = 8;          // u32 size, u32 free-flag
    u8* base;
    u32 allocs_ = 0;

    void write_hdr(u8* p, u32 size, bool free) {
        u32* h = (u32*)p;
        h[0] = size; h[1] = free ? 1 : 0;
    }
    bool is_free(u8* p) const { return ((u32*)p)[1] != 0; }
    u32 block_size(u8* p) const { return ((u32*)p)[0]; }
};

// ---------------------------------------------------------------------------
// TextPool: reference-counted "text segments". Program binaries loaded from
// /bin are mapped read-only into every process that execs them, sharing the
// same physical frames (exactly like shared executable segments).
// ---------------------------------------------------------------------------
class TextPool {
public:
    struct PageRef { int pfn; u32 refcnt; };
    // key: (program-name hash, page index)
    std::map<u64, PageRef> pages;

    int get(PhysMem* phys, const std::string& name, u32 page_idx, const u8* src); // map+share
    void put(PhysMem* phys, const std::string& name, u32 page_idx);               // unmap
};

u64 hash_str(const std::string& s);
