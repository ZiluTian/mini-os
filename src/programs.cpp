// programs.cpp - the "binaries" of mini-os: user programs written in C++.
//
// Each program is a C++20 coroutine entry:  TaskCo entry(Task*, int, const char**)
// It talks to the kernel only through the os:: syscalls (and the u:: helpers),
// exactly like user code behind a trap gate. The registry (g_programs) is what
// populate_bin() stamps into /bin as MPB1 "binaries" that execve loads.
#include "kernel.h"
#include "u.h"
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>

// sh lives in shell.cpp
TaskCo sh_entry(Task*, int, const char**);

static bool is_num(const char* s) {
    if (!s || !*s) return false;
    for (const char* p = s; *p; p++) if (!isdigit((u8)*p)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// echo
// ---------------------------------------------------------------------------
static TaskCo echo_main(Task* me, int argc, const char** argv) {
    std::string s;
    for (int i = 1; i < argc; i++) { if (i > 1) s += " "; s += argv[i]; }
    s += "\n";
    co_await u::w(me, s.c_str());
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// cat [file...]  (no args: stdin -> stdout)
// ---------------------------------------------------------------------------
static TaskCo cat_main(Task* me, int argc, const char** argv) {
    std::string out;
    for (int i = 1; i < argc; i++) {
        SResult o = co_await u::openf(me, argv[i], O_RDONLY);
        if (o.i < 0) {
            char e[96];
            snprintf(e, sizeof e, "cat: cannot open '%s'\n", argv[i]);
            co_await u::w(me, e);
            co_return SResult{1, nullptr};
        }
        SResult r = co_await u::read_all(me, (int)o.i, out);
        co_await u::closef(me, (int)o.i);
        if (r.i < 0) { co_await u::w(me, "cat: read error\n"); co_return SResult{1, nullptr}; }
        out += "\n";
    }
    if (argc == 1) {
        SResult r = co_await u::read_all(me, 0, out);
        if (r.i < 0) co_return SResult{1, nullptr};
    }
    co_await u::w(me, out.c_str());
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// ls [dir]
// ---------------------------------------------------------------------------
static TaskCo ls_main(Task* me, int argc, const char** argv) {
    std::string dir = argc > 1 ? std::string(argv[1]) : std::string(".");
    SResult o = co_await u::openf(me, dir.c_str(), O_RDONLY);
    if (o.i < 0) {
        char e[96];
        snprintf(e, sizeof e, "ls: cannot open '%s'\n", dir.c_str());
        co_await u::w(me, e);
        co_return SResult{1, nullptr};
    }
    int fd = (int)o.i;
    std::string out;
    for (;;) {
        SResult sv = co_await u::scratch(me, 64 * 32 + 128);
        if (sv.i == 0) break;
        u32 base = (u32)sv.i;
        SResult r = co_await os::readdir(me, fd, base, 64 * 32);
        if (r.i <= 0) break;
        DirEnt ents[64];
        co_await os::copyout(me, base, (u32)r.i * 32, (s64)ents);
        for (u32 i = 0; i < (u32)r.i; i++) {
            std::string name(ents[i].name);
            // mark directories (stat each entry; relative to the listing dir)
            std::string probe = (dir == "." ? std::string() : dir + "/") + name;
            SResult pv = co_await u::strva(me, probe.c_str());
            if (pv.i) {
                StatInfo si{};
                SResult st = co_await os::stat(me, (u32)pv.i, (u32)probe.size() + 1, (u32)pv.i + 1024);
                if (st.i == 0) {
                    co_await os::copyout(me, (u32)pv.i + 1024, sizeof si, (s64)&si);
                    if (si.type == 2) name += "/";
                }
            }
            out += name + "\n";
        }
    }
    co_await u::closef(me, fd);
    co_await u::w(me, out.c_str());
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// ps
// ---------------------------------------------------------------------------
static TaskCo ps_main(Task* me, int, const char**) {
    SResult sv = co_await u::scratch(me, 64 * sizeof(PsInfo));
    if (sv.i == 0) { co_await u::w(me, "ps: out of memory\n"); co_return SResult{1, nullptr}; }
    SResult r = co_await os::ps(me, (u32)sv.i, 64 * sizeof(PsInfo));
    if (r.i <= 0) { co_await u::w(me, "ps: no processes\n"); co_return SResult{0, nullptr}; }
    PsInfo ps[64];
    co_await os::copyout(me, (u32)sv.i, (u32)r.i * sizeof(PsInfo), (s64)ps);
    std::string out;
    char line[96];
    snprintf(line, sizeof line, "%4s %4s %3s  %-12s %-2s %8s %5s\n",
             "PID", "PPID", "PRIO", "COMMAND", "ST", "TICKS", "PAGES");
    out += line;
    for (u32 i = 0; i < (u32)r.i; i++) {
        snprintf(line, sizeof line, "%4u %4u %3d  %-12.12s %c %8llu %5u\n",
                 ps[i].pid, ps[i].ppid, ps[i].prio, ps[i].comm, ps[i].state,
                 (unsigned long long)ps[i].ticks_used, ps[i].pages);
        out += line;
    }
    co_await u::w(me, out.c_str());
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// meminfo
// ---------------------------------------------------------------------------
static TaskCo meminfo_main(Task* me, int, const char**) {
    SResult sv = co_await u::scratch(me, sizeof(MemInfo));
    if (sv.i == 0) co_return SResult{1, nullptr};
    SResult r = co_await os::meminfo(me, (u32)sv.i, sizeof(MemInfo));
    if (r.i < 0) { co_await u::w(me, "meminfo: error\n"); co_return SResult{1, nullptr}; }
    MemInfo mi{};
    co_await os::copyout(me, (u32)sv.i, sizeof mi, (s64)&mi);
    char line[192];
    snprintf(line, sizeof line,
             "mem: %u MB total | %u pages used | %u free | %u COW-shared | %u shared-text\n"
             "kernel heap allocations: %llu\n",
             mi.total_pages / 256, mi.used_pages, mi.free_pages,
             mi.cow_frames, mi.text_pool_pages, (unsigned long long)mi.kheap_allocs);
    co_await u::w(me, line);
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// netstat
// ---------------------------------------------------------------------------
static TaskCo netstat_main(Task* me, int, const char**) {
    SResult sv = co_await u::scratch(me, sizeof(NetInfo));
    if (sv.i == 0) co_return SResult{1, nullptr};
    SResult r = co_await os::netinfo(me, (u32)sv.i, sizeof(NetInfo));
    if (r.i < 0) { co_await u::w(me, "netstat: error\n"); co_return SResult{1, nullptr}; }
    NetInfo ni{};
    co_await os::copyout(me, (u32)sv.i, sizeof ni, (s64)&ni);
    std::string out;
    char line[128];
    snprintf(line, sizeof line, "eth0 %s (%s)\n", me->k->ip_str(ni.ip).c_str(), ni.mac);
    out += line;
    snprintf(line, sizeof line, "  frames: tx %llu rx %llu | bytes: tx %llu rx %llu\n",
             (unsigned long long)ni.tx_frames, (unsigned long long)ni.rx_frames,
             (unsigned long long)ni.tx_bytes, (unsigned long long)ni.rx_bytes);
    out += line;
    snprintf(line, sizeof line, "  tcp: tx %llu rx %llu retrans %llu dropped %llu\n",
             (unsigned long long)ni.seg_tx, (unsigned long long)ni.seg_rx,
             (unsigned long long)ni.retrans, (unsigned long long)ni.dropped);
    out += line;
    snprintf(line, sizeof line, "  sockets %u conns %u arp entries %u\n",
             ni.sockets, ni.conns, ni.arp_entries);
    out += line;
    snprintf(line, sizeof line, "  remote host: icmp %u udp-echo %u http %u\n",
             ni.icmp_replies, ni.udp_echoes, ni.http_hits);
    out += line;
    co_await u::w(me, out.c_str());
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// sleep <ms>
// ---------------------------------------------------------------------------
static TaskCo sleep_main(Task* me, int argc, const char** argv) {
    u32 ms = 1000;
    if (argc > 1 && is_num(argv[1])) ms = (u32)strtoul(argv[1], nullptr, 10);
    co_await os::nanosleep(me, ms);
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// date  (the OS has no RTC: it reports its own clock)
// ---------------------------------------------------------------------------
static TaskCo date_main(Task* me, int, const char**) {
    SResult r = co_await os::gettime(me);
    char line[96];
    snprintf(line, sizeof line, "mini-os clock: %lld ms uptime (%llu ticks)\n",
             (long long)r.i, (unsigned long long)(uintptr_t)r.p);
    co_await u::w(me, line);
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// uname
// ---------------------------------------------------------------------------
static TaskCo uname_main(Task* me, int, const char**) {
    SResult sv = co_await u::scratch(me, sizeof(UnameInfo));
    if (sv.i == 0) co_return SResult{1, nullptr};
    SResult r = co_await os::uname(me, (u32)sv.i, sizeof(UnameInfo));
    if (r.i < 0) { co_await u::w(me, "uname: error\n"); co_return SResult{1, nullptr}; }
    UnameInfo ui{};
    co_await os::copyout(me, (u32)sv.i, sizeof ui, (s64)&ui);
    char line[160];
    snprintf(line, sizeof line,
             "%s %s %s | up %llu ticks | %u/%u pages used\n",
             ui.os, ui.release, ui.machine,
             (unsigned long long)ui.uptime_ticks, ui.used_pages, ui.npages);
    co_await u::w(me, line);
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// mkdir / rmdir / rm / mv
// ---------------------------------------------------------------------------
static TaskCo mkdir_main(Task* me, int argc, const char** argv) {
    if (argc < 2) { co_await u::w(me, "usage: mkdir <dir>\n"); co_return SResult{1, nullptr}; }
    SResult sv = co_await u::strva(me, argv[1]);
    SResult r = co_await os::mkdir(me, (u32)sv.i, (u32)strlen(argv[1]) + 1);
    if (r.i < 0) {
        char e[96];
        snprintf(e, sizeof e, "mkdir: %s: failed\n", argv[1]);
        co_await u::w(me, e);
        co_return SResult{1, nullptr};
    }
    co_return SResult{0, nullptr};
}

static TaskCo rmdir_main(Task* me, int argc, const char** argv) {
    if (argc < 2) { co_await u::w(me, "usage: rmdir <dir>\n"); co_return SResult{1, nullptr}; }
    SResult sv = co_await u::strva(me, argv[1]);
    SResult r = co_await os::rmdir(me, (u32)sv.i, (u32)strlen(argv[1]) + 1);
    if (r.i < 0) {
        char e[96];
        snprintf(e, sizeof e, "rmdir: %s: failed\n", argv[1]);
        co_await u::w(me, e);
        co_return SResult{1, nullptr};
    }
    co_return SResult{0, nullptr};
}

static TaskCo rm_main(Task* me, int argc, const char** argv) {
    if (argc < 2) { co_await u::w(me, "usage: rm <file>\n"); co_return SResult{1, nullptr}; }
    SResult sv = co_await u::strva(me, argv[1]);
    SResult r = co_await os::unlink(me, (u32)sv.i, (u32)strlen(argv[1]) + 1);
    if (r.i < 0) {
        char e[96];
        snprintf(e, sizeof e, "rm: %s: failed\n", argv[1]);
        co_await u::w(me, e);
        co_return SResult{1, nullptr};
    }
    co_return SResult{0, nullptr};
}

static TaskCo mv_main(Task* me, int argc, const char** argv) {
    if (argc < 3) { co_await u::w(me, "usage: mv <from> <to>\n"); co_return SResult{1, nullptr}; }
    SResult sv1 = co_await u::strva(me, argv[1]);
    SResult sv2 = co_await u::strva(me, argv[2]);   // clobbers the first VA
    // re-stage argv[1] after argv[2] in scratch
    SResult sv = co_await u::scratch(me, (u32)strlen(argv[1]) + (u32)strlen(argv[2]) + 2);
    u32 base = (u32)sv.i;
    co_await os::copyin(me, (s64)argv[1], (u32)strlen(argv[1]) + 1, base);
    co_await os::copyin(me, (s64)argv[2], (u32)strlen(argv[2]) + 1, base + (u32)strlen(argv[1]) + 1);
    SResult r = co_await os::rename(me, base, (u32)strlen(argv[1]) + 1,
                                    base + (u32)strlen(argv[1]) + 1, (u32)strlen(argv[2]) + 1);
    if (r.i < 0) {
        co_await u::w(me, "mv: failed\n");
        co_return SResult{1, nullptr};
    }
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// ping [host] [count]   (host defaults to "remote" = 192.168.1.2)
// ---------------------------------------------------------------------------
static TaskCo ping_main(Task* me, int argc, const char** argv) {
    std::string host = "remote";
    u32 count = 4;
    if (argc > 1) host = argv[1];
    if (argc > 2 && is_num(argv[2])) count = (u32)strtoul(argv[2], nullptr, 10);
    if (count < 1) count = 1;
    if (count > 32) count = 32;

    SResult sv = co_await u::strva(me, host.c_str());
    SResult rv = co_await os::resolve(me, (u32)sv.i, (u32)host.size() + 1);
    if (rv.i < 0) {
        char e[96];
        snprintf(e, sizeof e, "ping: unknown host '%s'\n", host.c_str());
        co_await u::w(me, e);
        co_return SResult{1, nullptr};
    }
    u32 ip = (u32)rv.i;
    for (u32 i = 0; i < count; i++) {
        SResult r = co_await os::ping(me, ip);
        char line[96];
        if (r.i < 0)
            snprintf(line, sizeof line, "ping %s: request timed out\n", me->k->ip_str(ip).c_str());
        else
            snprintf(line, sizeof line, "%llu bytes from %s: time = %lld ms\n",
                     (unsigned long long)(i + 1), me->k->ip_str(ip).c_str(), (long long)r.i);
        co_await u::w(me, line);
    }
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// udpecho [msg...]   sends to the remote host's UDP echo port (7)
// ---------------------------------------------------------------------------
static TaskCo udpecho_main(Task* me, int argc, const char** argv) {
    std::string msg;
    for (int i = 1; i < argc; i++) { if (i > 1) msg += " "; msg += argv[i]; }
    if (msg.empty()) msg = "hello";

    SResult sv = co_await u::strva(me, "remote");
    SResult rv = co_await os::resolve(me, (u32)sv.i, 7);
    if (rv.i < 0) { co_await u::w(me, "udpecho: unknown host 'remote'\n"); co_return SResult{1, nullptr}; }

    SResult sf = co_await os::socket(me, SOCK_DGRAM, 0);
    if (sf.i < 0) { co_await u::w(me, "udpecho: socket failed\n"); co_return SResult{1, nullptr}; }
    int fd = (int)sf.i;
    co_await os::connect(me, fd, (u32)rv.i, 7);

    SResult sv2 = co_await u::scratch(me, (u32)msg.size() + 1);
    co_await os::copyin(me, (s64)msg.data(), (u32)msg.size(), (u32)sv2.i);
    SResult sr = co_await os::send(me, fd, (u32)sv2.i, (u32)msg.size());
    if (sr.i < 0) { co_await u::w(me, "udpecho: send failed\n"); co_await os::close(me, fd); co_return SResult{1, nullptr}; }

    SResult rr = co_await os::recv(me, fd, (u32)sv2.i, 256);
    if (rr.i <= 0) {
        co_await u::w(me, "udpecho: no reply from 192.168.1.2:7\n");
        co_await os::close(me, fd);
        co_return SResult{1, nullptr};
    }
    char buf[256] = {0};
    co_await os::copyout(me, (u32)sv2.i, (u32)rr.i, (s64)buf);
    std::string line = std::string("echo from 192.168.1.2:7: ") + std::string(buf, (size_t)rr.i) + "\n";
    co_await u::w(me, line.c_str());
    co_await os::close(me, fd);
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// httpd [port]   - a small HTTP/1.0 server serving /www
// ---------------------------------------------------------------------------
static TaskCo httpd_main(Task* me, int argc, const char** argv) {
    u16 port = 80;
    if (argc > 1 && is_num(argv[1])) port = (u16)strtoul(argv[1], nullptr, 10);

    SResult sf = co_await os::socket(me, SOCK_STREAM, port);
    if (sf.i < 0) { co_await u::w(me, "httpd: socket failed\n"); co_return SResult{1, nullptr}; }
    int lfd = (int)sf.i;
    SResult lb = co_await os::bind(me, lfd, port);
    if (lb.i < 0) { co_await u::w(me, "httpd: port busy\n"); co_return SResult{1, nullptr}; }
    co_await os::listen(me, lfd);
    char line[64];
    snprintf(line, sizeof line, "httpd: listening on 0.0.0.0:%u\n", port);
    co_await u::w(me, line);

    for (;;) {
        SResult ar = co_await os::accept(me, lfd);
        if (ar.i == -(s64)E_INTR) continue;      // signal: back to the top
        if (ar.i < 0) continue;                  // e.g. listener gone
        int cfd = (int)ar.i;

        // read the (short) request
        std::string req;
        for (int tries = 0; tries < 8 && req.find("\r\n\r\n") == std::string::npos; tries++) {
            SResult sv = co_await u::scratch(me, 512);
            if (sv.i == 0) break;
            SResult rr = co_await os::recv(me, cfd, (u32)sv.i, 256);
            if (rr.i <= 0) break;
            char chunk[256];
            co_await os::copyout(me, (u32)sv.i, (u32)rr.i, (s64)chunk);
            req.append(chunk, (size_t)rr.i);
        }

        // parse: GET <path> HTTP/...
        std::string path = "/";
        size_t sp = req.find(' ');
        if (sp != std::string::npos) {
            size_t sp2 = req.find(' ', sp + 1);
            path = req.substr(sp + 1, sp2 == std::string::npos ? std::string::npos : sp2 - sp - 1);
        }
        std::string fpath = (path == "/") ? std::string("/www/index.html") : "/www" + path;

        std::string body;
        SResult fr = co_await u::file_read(me, fpath.c_str(), body);
        std::string resp;
        if (fr.i < 0) {
            resp = "HTTP/1.0 404 Not Found\r\nContent-Length: 13\r\n\r\nnot found\r\n";
        } else {
            char hdr[96];
            snprintf(hdr, sizeof hdr,
                     "HTTP/1.0 200 OK\r\nContent-Type: text/html\r\nContent-Length: %llu\r\n\r\n",
                     (unsigned long long)body.size());
            resp = std::string(hdr) + body;
        }

        SResult sv = co_await u::scratch(me, (u32)resp.size() + 1);
        if (sv.i) {
            co_await os::copyin(me, (s64)resp.data(), (u32)resp.size(), (u32)sv.i);
            s64 done = 0;
            while (done < (s64)resp.size()) {
                SResult sr = co_await os::send(me, cfd, (u32)sv.i + (u32)done,
                                               (u32)(resp.size() - (size_t)done));
                if (sr.i <= 0) break;
                done += sr.i;
            }
        }
        co_await os::close(me, cfd);             // FIN the client
    }
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// wget [url]   (http://host[:port]/path, defaults to http://localhost:80/)
// ---------------------------------------------------------------------------
static TaskCo wget_main(Task* me, int argc, const char** argv) {
    std::string url = argc > 1 ? std::string(argv[1]) : "http://localhost:80/";
    size_t p = url.find("://");
    if (p != std::string::npos) url = url.substr(p + 3);
    std::string host = "localhost", path = "/", port = "80";
    size_t sl = url.find('/');
    std::string hp = (sl == std::string::npos) ? url : url.substr(0, sl);
    if (sl != std::string::npos) path = url.substr(sl);
    size_t cl = hp.find(':');
    if (cl != std::string::npos) { port = hp.substr(cl + 1); host = hp.substr(0, cl); }
    else host = hp;
    if (host.empty()) host = "localhost";
    u16 pr = 80;
    if (is_num(port.c_str())) pr = (u16)strtoul(port.c_str(), nullptr, 10);

    SResult sv = co_await u::strva(me, host.c_str());
    SResult rv = co_await os::resolve(me, (u32)sv.i, (u32)host.size() + 1);
    if (rv.i < 0) {
        char e[96];
        snprintf(e, sizeof e, "wget: unknown host '%s'\n", host.c_str());
        co_await u::w(me, e);
        co_return SResult{1, nullptr};
    }

    SResult sf = co_await os::socket(me, SOCK_STREAM, 0);
    if (sf.i < 0) { co_await u::w(me, "wget: socket failed\n"); co_return SResult{1, nullptr}; }
    int fd = (int)sf.i;
    SResult cr = co_await os::connect(me, fd, (u32)rv.i, pr);
    if (cr.i < 0) {
        co_await u::w(me, "wget: connect failed\n");
        co_await os::close(me, fd);
        co_return SResult{1, nullptr};
    }

    std::string req = "GET " + path + " HTTP/1.0\r\nHost: " + host + "\r\n\r\n";
    SResult sv2 = co_await u::scratch(me, (u32)req.size() + 1);
    co_await os::copyin(me, (s64)req.data(), (u32)req.size(), (u32)sv2.i);
    SResult sr = co_await os::send(me, fd, (u32)sv2.i, (u32)req.size());
    if (sr.i < 0) { co_await u::w(me, "wget: send failed\n"); co_await os::close(me, fd); co_return SResult{1, nullptr}; }

    std::string resp;
    for (;;) {
        SResult r3 = co_await u::scratch(me, 512);
        if (r3.i == 0) break;
        SResult rr = co_await os::recv(me, fd, (u32)r3.i, 512);
        if (rr.i < 0) break;
        if (rr.i == 0) break;                     // FIN
        char chunk[512];
        co_await os::copyout(me, (u32)r3.i, (u32)rr.i, (s64)chunk);
        resp.append(chunk, (size_t)rr.i);
    }
    co_await os::close(me, fd);

    size_t e = resp.find("\r\n\r\n");
    std::string body = (e == std::string::npos) ? resp : resp.substr(e + 4);
    if (body.empty()) { co_await u::w(me, "wget: empty response\n"); co_return SResult{1, nullptr}; }
    co_await u::w(me, body.c_str());
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// stress [n]  - fork n workers that mix sleep + yield; parent reaps all
// ---------------------------------------------------------------------------
static TaskCo stress_child(Task* me) {
    for (int i = 0; i < 5; i++) {
        co_await os::nanosleep(me, 20 + (u32)i * 10);
        co_await os::yield_(me);
    }
    co_return SResult{0, nullptr};
}

static TaskCo stress_main(Task* me, int argc, const char** argv) {
    u32 n = 4;
    if (argc > 1 && is_num(argv[1])) n = (u32)strtoul(argv[1], nullptr, 10);
    if (n < 1) n = 1;
    if (n > 16) n = 16;

    SResult sc = co_await os::setchild(me, (s64)&stress_child);
    if (sc.i < 0) { co_await u::w(me, "stress: setchild failed\n"); co_return SResult{1, nullptr}; }

    std::vector<u32> kids;
    for (u32 i = 0; i < n; i++) {
        SResult fr = co_await os::fork(me);
        if (fr.i > 0) kids.push_back((u32)fr.i);
    }
    u32 reaped = 0;
    while (reaped < kids.size()) {
        SResult r = co_await os::waitpid(me, -1);
        if (r.i == -(s64)E_INTR) continue;
        if (r.i <= 0) break;
        reaped++;
    }
    char line[96];
    snprintf(line, sizeof line, "stress: %u/%u workers done\n", reaped, n);
    co_await u::w(me, line);
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// mallbench  - mmap/touch/munmap cycles against the MMU
// ---------------------------------------------------------------------------
static TaskCo mallbench_main(Task* me, int, const char**) {
    std::string out;
    u8 one = 0xA5;
    const u32 want = 256 * 1024;                    // 256 KB per round
    for (int round = 1; round <= 3; round++) {
        SResult r = co_await os::mmap(me, want);
        if (r.i < 0) {
            out += "mallbench: OOM at round " + std::to_string(round) + "\n";
            break;
        }
        u32 va = (u32)r.i;
        // touch every page of the allocation
        SResult sv = co_await u::scratch(me, PAGE);
        if (sv.i) {
            co_await os::copyin(me, (s64)&one, 1, (u32)sv.i);
            for (u32 off = 0; off < want; off += PAGE)
                co_await os::copyin(me, (s64)&one, 1, va + off);
        }
        // report the heap picture
        MemInfo mi{};
        SResult sv2 = co_await u::scratch(me, sizeof(MemInfo));
        if (sv2.i) {
            SResult mr = co_await os::meminfo(me, (u32)sv2.i, sizeof mi);
            if (mr.i == 0) {
                co_await os::copyout(me, (u32)sv2.i, sizeof mi, (s64)&mi);
                char line[96];
                snprintf(line, sizeof line,
                         "mallbench round %d: 256 KB touched, %u pages in use (%u COW, %u text)\n",
                         round, mi.used_pages, mi.cow_frames, mi.text_pool_pages);
                out += line;
            }
        }
        co_await os::munmap(me, va, want);
    }
    co_await u::w(me, out.c_str());
    co_return SResult{0, nullptr};
}

// ---------------------------------------------------------------------------
// fsbench  - write/read/verify 256 KB on the /tmp (tmpfs) filesystem
// ---------------------------------------------------------------------------
static TaskCo fsbench_main(Task* me, int, const char**) {
    const char* path = "/tmp/fsbench.bin";
    const u32 n = 256 * 1024;
    std::string data(n, 'x');
    for (u32 i = 0; i < n; i++) data[i] = (char)(i & 0xFF);

    SResult wr = co_await u::file_write(me, path, data.data(), n);
    std::string back;
    SResult rd = co_await u::file_read(me, path, back);
    SResult sv = co_await u::strva(me, path);
    co_await os::unlink(me, (u32)sv.i, (u32)strlen(path) + 1);

    bool ok = (wr.i == (s64)n) && (back.size() == n);
    if (ok) for (u32 i = 0; i < n; i++)
        if ((u8)back[i] != (u8)(i & 0xFF)) { ok = false; break; }

    std::string out = ok ? std::string("fsbench: wrote+read 256 KB on /tmp: OK\n")
                         : std::string("fsbench: FAILED (write=") + std::to_string((long long)wr.i) +
                               ", read=" + std::to_string((long long)rd.i) + ")\n";
    co_await u::w(me, out.c_str());
    co_return SResult{ok ? 0 : 1, nullptr};
}

// ---------------------------------------------------------------------------
// registry
// ---------------------------------------------------------------------------
std::vector<Program> g_programs = {
    {"sh",        "the mini-os shell", sh_entry},
    {"echo",      "print the arguments", echo_main},
    {"cat",       "print files (or stdin)", cat_main},
    {"ls",        "list a directory", ls_main},
    {"ps",        "list the processes", ps_main},
    {"meminfo",   "memory statistics", meminfo_main},
    {"netstat",   "network statistics", netstat_main},
    {"sleep",     "sleep <ms>", sleep_main},
    {"date",      "show the OS clock", date_main},
    {"uname",     "system information", uname_main},
    {"mkdir",     "create a directory", mkdir_main},
    {"rmdir",     "remove a directory", rmdir_main},
    {"rm",        "remove a file", rm_main},
    {"mv",        "rename a file", mv_main},
    {"ping",      "ICMP echo (ping [host] [count])", ping_main},
    {"udpecho",   "UDP echo to the remote host (port 7)", udpecho_main},
    {"httpd",     "HTTP server for /www (httpd [port])", httpd_main},
    {"wget",      "fetch an http:// url (port 80)", wget_main},
    {"stress",    "fork n worker processes (stress [n])", stress_main},
    {"mallbench", "mmap/touch/munmap exercise", mallbench_main},
    {"fsbench",   "tmpfs write/read/verify", fsbench_main},
};

const Program* find_program(const char* name) {
    for (auto& p : g_programs)
        if (strcmp(p.name, name) == 0) return &p;
    return nullptr;
}

TaskCo make_task_co(const Program* p, Task* me, int argc, const char** argv) {
    return p->entry(me, argc, argv);
}

// "program not found" entry: execve of an unknown name
static TaskCo program_missing(Task* m) { co_return SResult{-(s64)E_NOENT, nullptr}; }

TaskCo program_entry(const char* name, Task* me, int argc, const char** argv) {
    const Program* p = find_program(name);
    if (p) return p->entry(me, argc, argv);
    return program_missing(me);
}
