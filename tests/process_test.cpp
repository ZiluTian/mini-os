// process_test.cpp - fork/exec/wait/exit/kill lifecycle, signal delivery,
// and the init (pid 1) control block.
#include "test.h"

// ---------------------------------------------------------------------------
// init (pid 1) control block, right after boot (before the first step)
// ---------------------------------------------------------------------------
TEST(init_pcb_after_boot) {
    Booted b({ "exit" });
    T_OK(b.boot() == 0);
    Task* sh = b.k->task(1);
    T_OK(sh != nullptr);
    T_EQ(sh->pid, 1);
    T_EQ(sh->ppid, 0);
    T_EQ((int)sh->state, (int)TASK_READY);
    T_EQ(sh->prio, 10);
    T_OK(std::string(sh->comm) == "sh");
    T_OK(sh->exec_co);                       // execve staged the shell coroutine
    T_OK(sh->fd[0] && sh->fd[1] && sh->fd[2] == sh->fd[1]);
    T_EQ((s64)b.k->live_tasks(), 1);
}

// ---------------------------------------------------------------------------
// pure read syscalls, driven straight from the host
// ---------------------------------------------------------------------------
TEST(getpid_getppid_syscall) {
    Booted b({ "exit" });
    T_OK(b.boot() == 0);
    Task* sh = b.k->task(1);
    T_OK(sh);
    T_EQ(b.k->call_syscall(sh, SYS_GETPID).i, 1);
    T_EQ(b.k->call_syscall(sh, SYS_GETPPID).i, 0);
}

// ---------------------------------------------------------------------------
// a default-action signal delivered before the first step terminates the task
// ---------------------------------------------------------------------------
TEST(sigkill_unstarted_shell) {
    Booted b({ "exit" });
    T_OK(b.boot() == 0);
    Task* sh = b.k->task(1);
    T_OK(sh);
    b.k->kill_task(sh, SIGKILL);
    T_EQ((s64)sh->pending_sig.size(), 1);
    b.run();
    T_HAS(b.out(), "sh (pid 1) terminated by signal 9");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}

TEST(sigterm_default_terminates) {
    Booted b({ "exit" });
    T_OK(b.boot() == 0);
    Task* sh = b.k->task(1);
    T_OK(sh);
    b.k->kill_task(sh, SIGTERM);
    b.run();
    T_HAS(b.out(), "sh (pid 1) terminated by signal 15");
    T_OK(!b.k->task(1));
}

// ---------------------------------------------------------------------------
// fork + exec + wait: stress spawns N workers and reaps them all
// ---------------------------------------------------------------------------
TEST(fork_exec_wait_stress) {
    Booted b({ "stress 4", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "stress: 4/4 workers done");
    T_OK((s64)b.k->pids_total >= 5);          // shell + stress + 4 workers
    T_OK(!b.k->task(1));                      // the shell exited and was reaped
    T_EQ((s64)b.k->live_tasks(), 0);          // nobody leaked
}

// ---------------------------------------------------------------------------
// a background job is a real child, still alive after the shell moves on
// ---------------------------------------------------------------------------
TEST(background_job_runs_and_dies_on_exit) {
    Booted b({ "sleep 100 &", "ps", "exit" }, "ram", 4000);
    T_OK(boot_and_run(b));
    // ps (run right after the fork) must show the sleeping worker
    T_HAS(b.out(), "sleep");
    // `exit` SIGKILLs every live child, so the worker dies by signal 9
    T_HAS(b.out(), "sleep (pid");
    T_HAS(b.out(), "terminated by signal 9");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}

// ---------------------------------------------------------------------------
// the jobs builtin tracks background jobs and prunes the finished ones
// ---------------------------------------------------------------------------
TEST(jobs_builtin_lists_background) {
    Booted b({ "sleep 40 &", "jobs", "exit" }, "ram", 4000);
    T_OK(boot_and_run(b));
    // right after forking, the bg job is listed as a live background job
    T_HAS(b.out(), "[bg] pid");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}
