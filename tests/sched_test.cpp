// sched_test.cpp - scheduling: tick-driven sleep, round-robin under load,
// the tick watchdog, and direct syscall dispatch on a booted kernel.
#include "test.h"
#include <cstdio>
#include <cstring>

// parse "mini-os clock: <ms> ms uptime (<ticks> ticks)" from console output
static bool parse_clock(const std::string& s, long& ms, long& ticks) {
    size_t pos = s.rfind("mini-os clock: ");
    if (pos == std::string::npos) return false;
    const char* p = s.c_str() + pos + 15;
    return std::sscanf(p, "%ld ms uptime (%ld ticks)", &ms, &ticks) == 2;
}

// ---------------------------------------------------------------------------
TEST(sleep_and_simulated_clock) {
    Booted b({ "sleep 250", "date", "exit" });
    T_OK(boot_and_run(b));
    long ms = 0, ticks = 0;
    T_OK(parse_clock(b.out(), ms, ticks));
    T_OK(ticks >= 25);                 // 250 ms == 25 ticks, plus boot overhead
    T_EQ(ms, ticks * 10);             // the clock is the tick counter x 10 ms
}

// ---------------------------------------------------------------------------
TEST(stress_round_robin) {
    Booted b({ "stress 4", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "stress: 4/4 workers done");
    T_OK((s64)b.k->pids_total >= 5);              // shell + stress + 4 workers
    T_OK((s64)b.k->ctx_switches() > 20);          // the workers got interleaved
    T_OK(!b.k->task(1));                          // clean shutdown + reap
    T_EQ((s64)b.k->live_tasks(), 0);
}

// ---------------------------------------------------------------------------
// three background jobs all run; `exit` SIGKILLs every live child
// ---------------------------------------------------------------------------
TEST(many_background_jobs) {
    Booted b({ "sleep 100 &", "sleep 200 &", "sleep 300 &", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "sleep (pid");
    T_HAS(b.out(), "terminated by signal 9");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}

// ---------------------------------------------------------------------------
TEST(watchdog_halt) {
    Booted b({ "sleep 30000", "exit" }, "ram", /*max_ticks=*/300);
    T_EQ(b.boot(), 0);
    b.run();
    T_HAS(b.out(), "watchdog");        // halted by the tick budget, not by input
    T_OK(b.k->ticks() <= 310);
}

// ---------------------------------------------------------------------------
TEST(direct_syscall_and_sigkill) {
    Booted b({ "exit" });
    T_EQ(b.boot(), 0);
    Task* sh = b.k->task(1);
    T_OK(sh != nullptr);
    // pure syscalls can be driven straight from the host
    T_EQ(b.k->call_syscall(sh, SYS_GETPID).i, 1);
    T_EQ(b.k->call_syscall(sh, SYS_GETPPID).i, 0);
    // SIGKILL before the shell's first step: queued, delivered at its start
    b.k->kill_task(sh, SIGKILL);
    T_EQ((s64)sh->pending_sig.size(), 1);
    b.run();
    T_HAS(b.out(), "sh (pid 1) terminated by signal 9");
    T_OK(!b.k->task(1));               // terminated and reaped
}
