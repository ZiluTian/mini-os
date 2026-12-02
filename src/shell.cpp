// shell.cpp - /bin/sh: the mini-os shell (runs as pid 1).
//
// Features: builtins (cd, pwd, echo, exit, help, reboot, jobs), pipelines (|),
// redirection (< > >>), background jobs (&), signals: SIGINT (Ctrl+C) kills
// the foreground jobs, SIGCHLD is ignored (children are reaped via waitpid).
#include "kernel.h"
#include "u.h"
#include <string>
#include <vector>
#include <cstring>
#include <cctype>
#include <cstdio>

// ---------------------------------------------------------------------------
// SIGINT handler: kill the live foreground jobs (registered via the
// signal() syscall; the kernel invokes it on the shell's behalf).
// ---------------------------------------------------------------------------
static void shell_sigint(Task* t) {
    for (u32 pid : t->fg_jobs) {
        Task* v = t->k->task(pid);
        if (v) t->k->kill_task(v, SIGKILL);
    }
    t->fg_jobs.clear();
}

// ---------------------------------------------------------------------------
// line parsing
// ---------------------------------------------------------------------------
struct Cmd {
    std::vector<std::string> tokens;
    std::string in_file;     // '<'
    std::string out_file;    // '>' / '>>'
    int out_flags = O_TRUNC; // or O_APPEND
};

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && isspace((u8)s[b])) b++;
    while (e > b && isspace((u8)s[e - 1])) e--;
    return s.substr(b, e - b);
}

// Split on '|'; within a stage pull out '<' / '>' / '>>' redirects.
static bool parse_stages(const std::string& line, std::vector<Cmd>& stages, std::string& err) {
    size_t start = 0;
    for (size_t i = 0; i <= line.size(); i++) {
        if (i != line.size() && line[i] != '|') continue;
        std::string seg = trim(line.substr(start, i - start));
        start = i + 1;
        if (seg.empty()) { err = "empty pipeline stage"; return false; }

        Cmd c;
        size_t p = 0;
        while (p < seg.size()) {
            while (p < seg.size() && isspace((u8)seg[p])) p++;
            if (p >= seg.size()) break;
            size_t b = p;
            while (p < seg.size() && !isspace((u8)seg[p])) p++;
            std::string tok = seg.substr(b, p - b);
            if (tok == "<" || tok == ">" || tok == ">>") {
                while (p < seg.size() && isspace((u8)seg[p])) p++;
                size_t b2 = p;
                while (p < seg.size() && !isspace((u8)seg[p])) p++;
                std::string file = seg.substr(b2, p - b2);
                if (file.empty()) { err = "missing file name for redirect"; return false; }
                if (tok == "<") c.in_file = file;
                else { c.out_file = file; c.out_flags = (tok == ">>") ? O_APPEND : O_TRUNC; }
            } else {
                c.tokens.push_back(tok);
            }
        }
        if (c.tokens.empty()) { err = "empty command"; return false; }
        stages.push_back(std::move(c));
    }
    return true;
}

static std::string basename_of(const std::string& p) {
    size_t s = p.find_last_of('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

// ---------------------------------------------------------------------------
// pipeline execution: fork + exec (via forkprep), wire pipes / redirects
// ---------------------------------------------------------------------------
static TaskCo run_stages(Task* me, std::vector<Cmd>& stages, bool background) {
    int prev_r = -1;                          // read end of the previous pipe
    std::vector<int> shell_fds;               // fds the shell opened (closed after)
    std::vector<u32> kids;
    char ebuf[96];

    for (size_t i = 0; i < stages.size(); i++) {
        Cmd& c = stages[i];
        int in_fd = -1, out_fd = -1;

        if (i > 0) in_fd = prev_r;
        if (!c.in_file.empty()) {
            SResult o = co_await u::openf(me, c.in_file.c_str(), O_RDONLY);
            if (o.i < 0) {
                snprintf(ebuf, sizeof ebuf, "sh: cannot open '%s'\n", c.in_file.c_str());
                co_await u::w(me, ebuf);
                for (int f : shell_fds) co_await os::close(me, f);
                co_return SResult{0, nullptr};
            }
            in_fd = (int)o.i;
            shell_fds.push_back(in_fd);
        }
        if (i + 1 < stages.size()) {
            SResult sv = co_await u::scratch(me, 8);
            if (sv.i == 0) { co_await u::w(me, "sh: out of memory\n"); co_return SResult{0, nullptr}; }
            SResult pr = co_await os::pipe(me, (u32)sv.i);
            if (pr.i < 0) { co_await u::w(me, "sh: pipe failed\n"); co_return SResult{0, nullptr}; }
            u32 pfd[2] = {0, 0};
            co_await os::copyout(me, (u32)sv.i, 8, (s64)pfd);
            prev_r = (int)pfd[0];
            out_fd = (int)pfd[1];
            shell_fds.push_back(prev_r);
            shell_fds.push_back(out_fd);
        } else if (!c.out_file.empty()) {
            SResult o = co_await u::openf(me, c.out_file.c_str(), O_WRONLY | O_CREAT | c.out_flags);
            if (o.i < 0) {
                snprintf(ebuf, sizeof ebuf, "sh: cannot create '%s'\n", c.out_file.c_str());
                co_await u::w(me, ebuf);
                for (int f : shell_fds) co_await os::close(me, f);
                co_return SResult{0, nullptr};
            }
            out_fd = (int)o.i;
            shell_fds.push_back(out_fd);
        }

        // resolve the program; build the argv blob (u32 argc + NUL strings)
        std::string name = c.tokens[0];
        if (!find_program(basename_of(name).c_str())) {
            snprintf(ebuf, sizeof ebuf, "sh: %s: not found\n", name.c_str());
            co_await u::w(me, ebuf);
            for (int f : shell_fds) co_await os::close(me, f);
            co_return SResult{0, nullptr};
        }
        std::string path = name.find('/') != std::string::npos ? name : "/bin/" + name;
        std::string blob;
        u32 argc32 = (u32)c.tokens.size();
        blob.append((const char*)&argc32, 4);
        for (auto& tk : c.tokens) { blob += tk; blob += '\0'; }

        // user memory: [argv blob][path]
        SResult sv = co_await u::scratch(me, (u32)blob.size() + (u32)path.size() + 1);
        if (sv.i == 0) { co_await u::w(me, "sh: out of memory\n"); co_return SResult{0, nullptr}; }
        u32 base = (u32)sv.i;
        co_await os::copyin(me, (s64)blob.data(), (u32)blob.size(), base);
        co_await os::copyin(me, (s64)path.data(), (u32)path.size() + 1, base + (u32)blob.size());

        SResult fp = co_await os::forkprep(me, base + (u32)blob.size(), (u32)path.size(),
                                           base, (u32)blob.size(), in_fd, out_fd);
        if (fp.i < 0) {
            snprintf(ebuf, sizeof ebuf, "sh: %s: cannot prepare\n", name.c_str());
            co_await u::w(me, ebuf);
            for (int f : shell_fds) co_await os::close(me, f);
            co_return SResult{0, nullptr};
        }
        SResult fr = co_await os::fork(me);
        if (fr.i < 0) {
            co_await u::w(me, "sh: fork failed\n");
            for (int f : shell_fds) co_await os::close(me, f);
            co_return SResult{0, nullptr};
        }
        kids.push_back((u32)fr.i);
        (background ? me->bg_jobs : me->fg_jobs).push_back((u32)fr.i);
        // prev_r (this stage's input pipe) must survive: the next stage's
        // in_fd is exactly this read end.
    }

    // the shell closes every fd it arranged; the children hold their copies
    for (int f : shell_fds) co_await os::close(me, f);

    if (!background) {
        u32 reaped = 0;
        while (reaped < kids.size()) {
            SResult r = co_await os::waitpid(me, -1);
            if (r.i == -(s64)E_INTR) continue;    // signal (Ctrl+C) -> retry
            if (r.i <= 0) break;
            reaped++;
        }
        me->fg_jobs.clear();
    }
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// builtins
// ---------------------------------------------------------------------------
// returns: i == 0 handled (stay), 1 not a builtin (try as a program), 2 exit
static TaskCo run_builtin(Task* me, std::vector<std::string>& toks, std::string& cwd) {
    const std::string& cmd = toks[0];
    char ebuf[128];

    if (cmd == "cd") {
        std::string target = toks.size() > 1 ? toks[1] : "/";
        SResult sv = co_await u::strva(me, target.c_str());
        SResult r = co_await os::chdir(me, (u32)sv.i, (u32)target.size() + 1);
        if (r.i < 0) {
            snprintf(ebuf, sizeof ebuf, "cd: %s: no such directory\n", target.c_str());
            co_await u::w(me, ebuf);
        } else {
            SResult gc = co_await os::getcwd(me, me->scratch_va + 64, 256);
            if (gc.i > 0) {
                char buf[288] = {0};
                co_await os::copyout(me, me->scratch_va + 64, (u32)gc.i, (s64)buf);
                cwd = buf;
            }
        }
        co_return SResult{0, nullptr};
    }

    if (cmd == "pwd") {
        std::string s = cwd.empty() ? "/" : cwd;
        s += "\n";
        co_await u::w(me, s.c_str());
        co_return SResult{0, nullptr};
    }

    if (cmd == "echo") {
        std::string s;
        for (size_t i = 1; i < toks.size(); i++) { if (i > 1) s += " "; s += toks[i]; }
        s += "\n";
        co_await u::w(me, s.c_str());
        co_return SResult{0, nullptr};
    }

    if (cmd == "exit") {
        // kill every live child (foreground or background)
        SResult sv = co_await u::scratch(me, 64 * sizeof(PsInfo));
        if (sv.i) {
            SResult pr = co_await os::ps(me, (u32)sv.i, 64 * sizeof(PsInfo));
            if (pr.i > 0) {
                PsInfo ps[64];
                co_await os::copyout(me, (u32)sv.i, (u32)pr.i * (u32)sizeof(PsInfo), (s64)ps);
                SResult gp = co_await os::getpid(me);
                u32 mepid = (u32)gp.i;
                for (u32 i = 0; i < (u32)pr.i; i++)
                    if (ps[i].ppid == mepid && ps[i].state != 'Z')
                        me->k->kill_task(me->k->task(ps[i].pid), SIGKILL);
            }
        }
        me->fg_jobs.clear();
        co_return SResult{2, nullptr};
    }

    if (cmd == "reboot") {
        co_await u::w(me, "rebooting: power off\n");
        me->k->halt();
        co_return SResult{2, nullptr};
    }

    if (cmd == "jobs") {
        // prune jobs that have already terminated (zombie = exited, un-reaped)
        auto prune = [&](std::vector<u32>& v) {
            for (auto it = v.begin(); it != v.end();) {
                Task* j = me->k->task(*it);
                it = (j && j->state != TASK_ZOMBIE) ? ++it : v.erase(it);
            }
        };
        prune(me->fg_jobs);
        prune(me->bg_jobs);
        if (me->fg_jobs.empty() && me->bg_jobs.empty()) {
            co_await u::w(me, "no jobs\n");
            co_return SResult{0, nullptr};
        }
        for (u32 pid : me->fg_jobs) {
            snprintf(ebuf, sizeof ebuf, "  [fg] pid %u\n", pid);
            co_await u::w(me, ebuf);
        }
        for (u32 pid : me->bg_jobs) {
            snprintf(ebuf, sizeof ebuf, "  [bg] pid %u\n", pid);
            co_await u::w(me, ebuf);
        }
        co_return SResult{0, nullptr};
    }

    if (cmd == "help") {
        const char* h =
            "mini-os shell - commands:\n"
            "  builtins : cd, pwd, echo, exit, help, reboot, jobs\n"
            "  programs : ls cat ps meminfo netstat sleep date uname ping udpecho\n"
            "             echo mkdir rmdir rm mv httpd wget stress mallbench fsbench\n"
            "  syntax   : cmd | cmd, < in > out >> append, cmd & (background)\n"
            "  signals  : Ctrl+C kills the foreground job, Ctrl+D exits the shell\n";
        co_await u::w(me, h);
        co_return SResult{0, nullptr};
    }

    co_return SResult{1, nullptr};     // not a builtin
}

// ---------------------------------------------------------------------------
// the shell body
// ---------------------------------------------------------------------------
TaskCo sh_entry(Task* me, int argc, const char** argv) {
    (void)argc; (void)argv;

    // signal dispositions
    co_await os::signal(me, SIGINT, (s64)&shell_sigint);
    co_await os::signal(me, SIGCHLD, -2);      // zombies only; waitpid collects

    std::string cwd = "/";
    co_await u::w(me, "mini-os shell ready (type 'help' for commands)\n");

    for (;;) {
        std::string prompt = "mini-os:" + cwd + "$ ";
        SResult pw = co_await u::w(me, prompt.c_str());
        if (pw.i < 0) break;

        SResult lr = co_await u::read_line(me, 0, 255);
        if (lr.i == 0) break;                 // EOF: script done / Ctrl+D
        if (lr.i < 0) continue;               // -EINTR (Ctrl+C): show a fresh prompt

        char line[256] = {0};
        co_await os::copyout(me, (u32)(uintptr_t)lr.p, (u32)lr.i, (s64)line);
        std::string l = trim(line);
        if (l.empty()) continue;

        bool background = false;
        if (l.back() == '&') {
            background = true;
            l = trim(l.substr(0, l.size() - 1));
            if (l.empty()) continue;
        }

        std::vector<Cmd> stages;
        std::string err;
        if (!parse_stages(l, stages, err)) {
            co_await u::w(me, ("sh: " + err + "\n").c_str());
            continue;
        }

        // builtins run in the shell itself (no fork, no redirects)
        if (stages.size() == 1 && stages[0].in_file.empty() && stages[0].out_file.empty()) {
            SResult br = co_await run_builtin(me, stages[0].tokens, cwd);
            if (br.i != 1) {
                if (br.i == 2) break;         // exit / reboot
                continue;
            }
        }
        co_await run_stages(me, stages, background);
    }

    co_return SResult{0, nullptr};
}
