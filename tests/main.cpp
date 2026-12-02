// main.cpp - test runner: executes every registered test, reports PASS/FAIL.
//
//   mini-os-tests            run all tests
//   mini-os-tests <filter>   run only tests whose name contains <filter>
#include "test.h"
#include <cstring>

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // unbuffered: output survives a crash
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0, failed = 0;

    for (auto& tc : test_registry()) {
        if (filter && !std::strstr(tc.name, filter)) continue;
        int before = g_fail_count();
        std::printf("[ RUN  ] %s\n", tc.name);
        tc.fn();
        bool ok = (g_fail_count() == before);
        std::printf("  %s %s\n", ok ? "PASS" : "FAIL", tc.name);
        ran++;
        if (!ok) failed++;
    }

    std::printf("\n%d test(s) run, %d failure(s)\n", ran, failed);
    return failed ? 1 : 0;
}
