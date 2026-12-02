// task.cpp - task-level coroutine entries
#include "task.h"
#include "kernel.h"

Task* g_minos_task = nullptr;   // set by the kernel around every coroutine resume

// Default policy coroutine for a freshly forked child:
//  - apply the staged fd redirections (dup2 in_fd->0, out_fd->1);
//  - exec the staged program (the classic shell fork+exec idiom);
//  - if nothing was staged, the child did nothing: exit with 127.
TaskCo kernel_fork_entry(Task* me) {
    // a fresh process starts with default signal disposition; handlers are
    // inherited by the child but the exec'd program sets up its own
    for (int i = 0; i < NSIG + 1; i++) me->sig_action[i] = -1;
    me->pending_sig.clear();

    if (me->exec_in >= 0) {
        SResult r = co_await os::dup2(me, me->exec_in, 0);
        if (r.i < 0) co_return SResult{126, nullptr};
    }
    if (me->exec_out >= 0) {
        SResult r = co_await os::dup2(me, me->exec_out, 1);
        if (r.i < 0) co_return SResult{126, nullptr};
    }
    // drop the extra fds the parent arranged (pipe ends, redirect files):
    // their descriptions are now referenced by 0/1
    for (int i = 3; i < MAXFD; i++)
        if (me->fd[i]) co_await os::close(me, i);

    if (me->exec_requested) {
        SResult r = co_await os::sys(me, SYS_EXECVE);
        // On success the kernel swaps this frame for the new program's frame,
        // so reaching co_return means exec failed.
        co_return SResult{r.i == 0 ? 0 : 127, nullptr};
    }
    co_return SResult{127, nullptr};
}
