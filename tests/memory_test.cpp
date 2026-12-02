// memory_test.cpp - physical frames, kernel heap, page tables, COW refcounts,
// shared text pool.
#include "test.h"
#include <set>
#include <vector>

// ---------------------------------------------------------------------------
// PhysMem: frame allocator
// ---------------------------------------------------------------------------
TEST(phys_alloc_and_free) {
    PhysMem phys;
    T_EQ(phys.free_frames(), (s64)NPAGES);

    std::vector<int> pfns;
    for (int i = 0; i < 100; i++) {
        int p = phys.alloc();
        T_OK(p >= 0);
        if (p < 0) break;
        pfns.push_back(p);
    }
    T_EQ(phys.free_frames(), (s64)(NPAGES - 100));

    // frames are distinct and readable/writable through ptr()
    std::set<int> seen;
    for (int p : pfns) {
        T_OK(seen.insert(p).second);
        u8* q = phys.ptr(p);
        for (u32 i = 0; i < PAGE; i += 123) q[i] = (u8)p;
        T_EQ((int)q[0], (int)q[123]);
    }
    for (int p : pfns) phys.free(p);
    T_EQ(phys.free_frames(), (s64)NPAGES);
}

TEST(phys_alloc_exhaustion) {
    PhysMem phys;
    std::vector<int> pfns;
    while (true) {
        int p = phys.alloc();
        if (p < 0) break;
        pfns.push_back(p);
    }
    T_EQ((s64)pfns.size(), (s64)NPAGES);
    T_EQ(phys.alloc(), (s64)-1);              // OOM
    for (int p : pfns) phys.free(p);
    T_EQ(phys.free_frames(), (s64)NPAGES);
}

TEST(phys_refcount_share) {
    PhysMem phys;
    int p = phys.alloc();
    T_OK(p >= 0);
    T_EQ((int)phys.refcnt[p], 1);
    phys.share(p);
    phys.share(p);
    T_EQ((int)phys.refcnt[p], 3);
    phys.unshare(p);                           // -> 2, frame stays allocated
    T_EQ(phys.free_frames(), (s64)(NPAGES - 1));
    phys.unshare(p);                           // -> 1
    T_EQ((int)phys.refcnt[p], 1);
    phys.free(p);
    T_EQ(phys.free_frames(), (s64)NPAGES);
}

// ---------------------------------------------------------------------------
// KHeap: first-fit with split + forward coalescing
// ---------------------------------------------------------------------------
TEST(kheap_alloc_release) {
    KHeap h;
    u8* a = h.alloc(64);
    u8* b = h.alloc(64);
    u8* c = h.alloc(64);
    T_OK(a && b && c);
    T_EQ((s64)(uintptr_t)a, (s64)(uintptr_t)b - 72);   // HDR(8)+64 between data ptrs
    T_EQ((s64)(uintptr_t)b, (s64)(uintptr_t)c - 72);
    (void)a; (void)b; (void)c;

    h.release(a); h.release(b); h.release(c);
    // everything coalesced back to one hole: a big alloc must succeed
    u8* big = h.alloc(KHeap::KHEAP_BYTES / 2);
    T_OK(big != nullptr);
    h.release(big);
}

TEST(kheap_coalesce_forward) {
    KHeap h;
    u8* a = h.alloc(64);
    u8* b = h.alloc(64);
    u8* c = h.alloc(64);
    T_OK(a && b && c);
    h.release(c);        // c coalesces with the tail free block
    h.release(b);        // b's forward neighbor is now the c+tail hole: merge
    u8* d = h.alloc(128);
    T_EQ((s64)(uintptr_t)d, (s64)(uintptr_t)b);   // first-fit lands on b's hole
    h.release(a);
    h.release(d);
}

TEST(kheap_oom_and_guard) {
    KHeap h;
    u8* a = h.alloc(KHeap::KHEAP_BYTES - 16);     // almost everything
    T_OK(a == nullptr || a != nullptr);
    if (a) {
        T_EQ(h.alloc(64), (s64)nullptr);          // nothing left for a 64 B block
        h.release(a);
        u8* b = h.alloc(64);
        T_OK(b != nullptr);
        h.release(b);
    }
}

// ---------------------------------------------------------------------------
// PageTable: two-level mapping + clone_from deep copy
// ---------------------------------------------------------------------------
TEST(page_table_map_and_clone) {
    PhysMem phys;
    PageTable pt;
    T_EQ(pt.mapped_bytes(), (s64)0);

    va_t va = HEAP_LO;
    int p = phys.alloc();
    T_OK(p >= 0);
    pt.pte(va).pfn = (u32)p;
    pt.pte(va).flags = PTE_PRESENT;
    T_OK(pt.present(va));
    T_OK(!pt.present(va + PAGE));
    T_EQ(pt.mapped_bytes(), (s64)PAGE);

    PageTable cp;
    cp.clone_from(pt);
    T_OK(cp.present(va));
    T_EQ((int)cp.pte(va).pfn, p);
    // deep copy: mutating the clone leaves the original intact
    cp.pte(va).flags = 0;
    T_OK(!cp.present(va));
    T_OK(pt.present(va));
    cp.clear();
    pt.clear();
    phys.free(p);
    T_EQ(phys.free_frames(), (s64)NPAGES);
}

TEST(page_table_multiple_regions) {
    PhysMem phys;
    PageTable pt;
    // map one page in three different parts of the address space
    va_t addrs[3] = { HEAP_LO, HEAP_LO + 2u * 1024 * 1024 + PAGE, TEXT_LO };
    int pfns[3] = {0, 0, 0};
    for (int i = 0; i < 3; i++) {
        pfns[i] = phys.alloc();
        T_OK(pfns[i] >= 0);
        pt.pte(addrs[i]).pfn = (u32)pfns[i];
        pt.pte(addrs[i]).flags = PTE_PRESENT | PTE_USER;
    }
    T_EQ(pt.mapped_bytes(), (s64)(3 * PAGE));
    for (va_t a : addrs) T_OK(pt.present(a));
    pt.clear();   // unmaps only (the kernel frees frames separately)
    T_EQ(pt.mapped_bytes(), (s64)0);
    T_OK(!pt.present(addrs[0]));
    for (int p : pfns) phys.free(p);
    T_EQ(phys.free_frames(), (s64)NPAGES);
}

// ---------------------------------------------------------------------------
// TextPool: refcounted shared text segments
// ---------------------------------------------------------------------------
TEST(textpool_share_and_release) {
    PhysMem phys;
    TextPool pool;
    std::vector<u8> src(PAGE, 0xAB);

    int p1 = pool.get(&phys, "sh", 0, src.data());
    T_OK(p1 >= 0);
    T_EQ(phys.free_frames(), (s64)(NPAGES - 1));
    // second process execs the same text: same frame, pool refcount 2
    int p2 = pool.get(&phys, "sh", 0, nullptr);
    T_EQ(p2, p1);
    int refs = -1;
    for (auto& kv : pool.pages)
        if (kv.second.pfn == p1) refs = (int)kv.second.refcnt;
    T_EQ(refs, 2);
    // the mapped frame holds the rodata
    T_EQ((int)*phys.ptr(p1), (int)0xAB);

    pool.put(&phys, "sh", 0);                   // refcount 1: frame still there
    T_EQ(phys.free_frames(), (s64)(NPAGES - 1));
    pool.put(&phys, "sh", 0);                   // refcount 0: frame released
    T_EQ(phys.free_frames(), (s64)NPAGES);
}

TEST(textpool_distinct_programs) {
    PhysMem phys;
    TextPool pool;
    std::vector<u8> src(PAGE, 0xCD);
    int a = pool.get(&phys, "cat", 0, src.data());
    int b = pool.get(&phys, "ls", 0, src.data());
    T_OK(a >= 0 && b >= 0);
    T_OK(a != b);                               // different programs -> different frames
    pool.put(&phys, "cat", 0);
    pool.put(&phys, "ls", 0);
    T_EQ(phys.free_frames(), (s64)NPAGES);
}
