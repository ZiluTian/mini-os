// test.h - micro test framework + booted-kernel harness for the mini-os tests.
//
// Each test boots a full (in-memory, script-fed) mini-os or exercises a
// subsystem directly, then asserts on observable state / console output.
// Deterministic: hw_threads = false, so the run loop synthesizes ticks.
#pragma once
#include "kernel.h"
#include <cstdio>
#include <string>
#include <vector>

struct TestCase {
    const char* name;
    void (*fn)();
};

inline std::vector<TestCase>& test_registry() {
    static std::vector<TestCase> r;
    return r;
}

inline int& g_fail_count() {
    static int n = 0;
    return n;
}

struct T {
    static void ok(bool cond, const char* what, const char* file, int line) {
        if (cond) return;
        std::printf("      FAIL %s:%d: %s\n", file, line, what);
        g_fail_count()++;
    }
    static void eq(s64 got, s64 want, const char* what, const char* file, int line) {
        if (got == want) return;
        std::printf("      FAIL %s:%d: %s (got %lld, want %lld)\n", file, line, what,
                    (long long)got, (long long)want);
        g_fail_count()++;
    }
    static void has(const std::string& hay, const char* needle, const char* what,
                    const char* file, int line) {
        if (hay.find(needle) != std::string::npos) return;
        std::printf("      FAIL %s:%d: %s (output lacks '%s')\n", file, line, what, needle);
        g_fail_count()++;
    }
    static void lacks(const std::string& hay, const char* needle, const char* what,
                      const char* file, int line) {
        if (hay.find(needle) == std::string::npos) return;
        std::printf("      FAIL %s:%d: %s (output unexpectedly contains '%s')\n",
                    file, line, what, needle);
        g_fail_count()++;
    }
};

#define T_OK(x)       ::T::ok(!!(x), #x, __FILE__, __LINE__)
#define T_EQ(a, b)    ::T::eq((s64)(a), (s64)(b), #a " == " #b, __FILE__, __LINE__)
#define T_HAS(hay, s) ::T::has((hay), (s), #hay " has " #s, __FILE__, __LINE__)
#define T_LACKS(hay, s) ::T::lacks((hay), (s), #hay " lacks " #s, __FILE__, __LINE__)

#define TEST(name)                                                              \
    static void test_##name();                                                  \
    static const bool reg_##name =                                              \
        (test_registry().push_back({#name, test_##name}), true);                \
    static void test_##name()

// Booted: bring up a whole mini-os, feed it scripted input lines, capture the
// console. `disk` = "ram" (default) for a throwaway filesystem, or a real
// image path for persistence tests.
struct Booted {
    MemSink sink;
    Kernel* k = nullptr;

    Booted(std::vector<std::string> input, const char* disk = "ram",
           u64 max_ticks = 60000, bool quiet = true) {
        Kernel::Options opt;
        opt.sink = &sink;
        opt.hw_threads = false;
        opt.quiet = quiet;
        opt.disk_path = disk;
        opt.input = std::move(input);
        opt.max_ticks = max_ticks;
        k = new Kernel(opt);
    }
    ~Booted() { if (k) delete k; }

    Booted(const Booted&) = delete;
    Booted& operator=(const Booted&) = delete;

    int boot() { return k ? k->boot() : -1; }
    void run() { if (k) k->run(); }
    const std::string& out() const { return sink.buf; }
};

// Boot + run in one shot; returns false if boot() failed.
inline bool boot_and_run(Booted& b) {
    if (b.boot() != 0) return false;
    b.run();
    return true;
}
