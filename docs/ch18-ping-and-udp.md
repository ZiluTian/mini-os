# Chapter 18 — Ping & UDP

Two protocols, two lessons. **ICMP** (`ping`) is "is that machine there,
and how long does a round trip take?" — the *diagnostic* protocol, and the
first one that sends *anything* over the wire. **UDP** is "hand this
datagram to a port, maybe it arrives" — the *connectionless* protocol, and
the one that makes the **socket** concept (Chapter 20) mean something.
Both are small; both expose a different failure mode of the wire.

## Name resolution: `/etc/hosts`

`ping remote` types a *name*, not an IP. Names resolve through the
filesystem — `/etc/hosts` (a *rootfs* file, written at boot, Chapter 15):

```
localhost 127.0.0.1
remote 192.168.1.2
mini-os 192.168.1.1
```

`sc_resolve` (syscall.cpp) is the resolver:

```cpp
SResult Kernel::sc_resolve(Task* t, s64 a0, s64 a1, s64, s64) {
    std::string name = user_cstr(this, t, (va_t)a0, (u32)a1);
    if (name.empty()) return SResult{-(s64)E_NOENT, nullptr};
    // literal IP?
    {
        size_t dots = name.find('.');
        if (dots != std::string::npos && name.size() <= 15) {
            bool allnum = true;
            for (char c : name)
                if (!((c >= '0' && c <= '9') || c == '.')) { allnum = false; break; }
            if (allnum) return SResult{(s64)ip_u32(name.c_str()), nullptr};
        }
    }
    // /etc/hosts
    Inode* ino = nullptr;
    if (rootfs.open_file(1, "etc/hosts", O_RDONLY, &ino) == 0 && ino) {
        std::string data(ino->size, '\0');
        if (ino->size)
            rootfs.read_data(ino, 0, (u8*)data.data(), ino->size);
        size_t pos = 0;
        while (pos < data.size()) {
            size_t eol = data.find('\n', pos);
            if (eol == std::string::npos) eol = data.size();
            std::string line = data.substr(pos, eol - pos);
            pos = eol + 1;
            size_t sp = line.find_first_of(" \t");
            if (sp == std::string::npos) continue;
            std::string ln = line.substr(0, sp);
            std::string ip = line.substr(sp + 1);
            if (ln == name) return SResult{(s64)ip_u32(ip.c_str()), nullptr};
        }
    }
    return SResult{-(s64)E_NOENT, nullptr};
}
```

- **A literal IP** (`192.168.1.2`) is detected (dots + all digits) and
  parsed directly — no file.
- **A name** is looked up line-by-line in `/etc/hosts` (`name ip`).
- **Miss** → `-E_NOENT`.

Note the *layering*: the resolver is a *syscall* that *reads a file* (the
VFS, Chapter 14/15) to answer a *networking* question. The "the network's
name service is a *file on the rootfs*" is a deliberate (and Unix-like)
choice: it means a program can `cat /etc/hosts` to see the mappings, and a
test can *change* a mapping and watch the resolver follow. (Real Unix does
this too — `nsswitch.conf` → `files`.)

## ICMP: the `ping`

ICMP's echo (ping) is a *request/reply* in one 12-byte header (Appendix B):

```cpp
struct IcmpHdr {                     // 12 bytes (+ echo payload)
    u8 type;                         // 0 reply, 8 request
    u8 code;
    u16 csum;
    u16 id;
    u16 seq;
    u32 data;
};
```

`ping` is *not* a socket — it is a **kernel service** with a *wait table*.
`sc_ping` → `net.ping_start` builds the echo *request*, sends it, and
*blocks the task* until the reply (or a timeout):

```cpp
s64 NetStack::ping_start(u32 dst, Task* t) {
    if (dst == 0) return -E_NOENT;
    u16 id = (u16)(t->pid & 0xFFFF);
    IcmpHdr h{};
    h.type = 8; h.code = 0;
    h.id = id; h.seq = (u16)(k->ticks() & 0xFFFF);
    h.data = 0x4D4E494Fu;
    h.csum = 0;
    h.csum = l4_cksum(PROTO_ICMP, ip, dst, sizeof h, (u8*)&h, 12);
    PingWait pw{t, id, dst, k->ticks()};
    pings.push_back(pw);
    ip_output(dst, (const u8*)&h, sizeof h, PROTO_ICMP);
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_PING;
    t->block_key = k->ticks();
    return 0;
}
```

- **`id = pid`.** The echo's `id` is the *pinger's pid* — so a *reply* is
  matched to *the task* that sent the request (the wait table is keyed on
  `id`). Two pinging tasks get *different* ids → their replies don't
  cross. (This is the "the identifier is *who asked*" idea, the same as a
  transaction id.)
- **`seq = tick`.** The sequence is the *tick* — it stamps *when* the
  request went out, so the *reply* can compute the round-trip time.
- **The wait.** `pings` holds `{task, id, dst, t0}`; the task is blocked
  (`BLK_PING`). The run loop's idle path *synthesizes ticks* while a
  `BLK_PING` task is blocked (Chapter 4's `timer_wake`), so the *timeout*
  can fire.

The *reply* comes back through `icmp_input`:

```cpp
} else if (h.type == 0) {            // echo reply -> match our ping
    for (auto it = pings.begin(); it != pings.end(); ++it) {
        if (it->id == h.id) {
            u64 rtt = (k->ticks() - it->t0) * 10;     // ms
            it->t->pending = SResult{(s64)rtt, nullptr};
            k->wake_task(it->t);
            pings.erase(it);
            return;
        }
    }
}
```

Match the reply's `id` to a waiting task, compute `rtt = (now - t0) * 10`
(one tick = 10 ms, Chapter 4), *wake the task with the rtt as the pending
value*, and drop the wait. The task's blocked `sc_ping` resumes with
`pending = rtt` → `sc_ping` returns `rtt` (Chapter 5's "the pending value
is the answer").

The *other* half of a ping is the **timeout** (`on_tick`):

```cpp
// ping timeouts
for (auto it = pings.begin(); it != pings.end();) {
    if (k->ticks() - it->t0 > 200) {
        it->t->pending = SResult{-(s64)E_TIMEDOUT, nullptr};
        k->wake_task(it->t);
        it = pings.erase(it);
    } else ++it;
}
```

No reply within *200 ticks* (2 s) → wake the task with `-E_TIMEDOUT`. So a
`ping` to a *dead* host (or a *cut* cable) returns an *error*, not a
hang — the round trip has a *deadline*, and the deadline is a *timer*
(`BLK_PING` is a `timer_wake` reason, Chapter 4).

> **Design decision. `ping` is a *kernel* wait, not a *socket*.** A real
> `ping` often uses a raw ICMP socket. We make it a *kernel service* with a
> `pings` wait table, because the *reply* arrives *asynchronously* in the
> kernel (in `icmp_input`, on a tick, *not* inside any task's syscall). The
> kernel has to *remember* "task X is waiting for an echo with id Y" and
> *wake X* when the reply (or the timeout) comes. That "remember + wake" is
> exactly the `block_key` / `waiter` / `pending` machinery (Chapter 4/6) —
> a *blocking kernel wait* — not a socket buffer. A socket would need the
> reply to be *delivered into a task's fd*, but the echo reply is *kernel
> control flow*, not *user data*. (The `ping` *program* just calls
> `os::ping(ip)` and prints the returned rtt — the *kernel* does the
> waiting.)

> **Pitfall we hit — a task dies while a ping is in flight.** `pings` holds
> a *raw* `Task*`. If the pinging task *terminates* (killed, or `co_return`)
> while its echo is still in flight, that `Task*` is *dangling* — the reply
> (or the 2 s timeout) would `wake_task` a *freed* task. The fix is
> `drop_task`, called from `task_terminate` (Chapter 13):
> ```cpp
> // A task that dies while a ping is in flight would leave a dangling Task*
> // in the ping table (woken by the reply or the 2 s timeout).
> void NetStack::drop_task(Task* t) {
>     for (auto it = pings.begin(); it != pings.end();)
>         it = (it->t == t) ? pings.erase(it) : std::next(it);
> }
> ```
> **Any table that holds a `Task*` and can outlive the task must be
> *cleaned* when the task dies** — the "a waiter is a *reference* the kernel
> must release" rule (Chapter 4's `clear_waiters`, generalized). The ping
> table, the socket `wait_rd`/`wait_ct`/`wait_acc` pointers (Chapter 20),
> and the pipe `rd_wait`/`wr_wait` (Chapter 14) are *all* such tables; they
> all get a "drop this task" path. (In practice `task_terminate` + the
> `clear_waiters` at the top of it cover the *blocked* case; `drop_task` is
> the explicit "forget my pending pings" for a task that dies *while
> blocked in a ping*.)

## The `ping` program

`ping_main` (programs.cpp) is thin — resolve, then a loop of `os::ping`:

```cpp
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
```

Each `os::ping` *blocks* the program (the kernel's ping wait) and returns
the rtt (or `-E_TIMEDOUT`). The *first* ping also triggers the *ARP
resolution* (Chapter 17) — the packet is queued until the ARP reply, so the
first rtt is a little larger (it includes the ARP round trip). `time = N ms`
is `rtt` (1 tick = 10 ms; the remote host's RTT is 1–3 ticks → 10–30 ms).

> **Run it.**
>
> ```
> mini-os:/$ ping
> 1 bytes from 192.168.1.2: time = 20 ms
> 2 bytes from 192.168.1.2: time = 20 ms
> 3 bytes from 192.168.1.2: time = 20 ms
> 4 bytes from 192.168.1.2: time = 20 ms
> mini-os:/$ ping mini-os
> 1 bytes from 192.168.1.1: time = 10 ms
> ...
> ```
>
> (`ping` defaults to `remote`, 4 packets. `ping mini-os` is *loopback* —
> 192.168.1.1 is *us*, so it's a 1-tick (10 ms) round trip, no wire. A
> `ping` to a *nonexistent* IP (e.g. `ping 192.168.1.99`) times out after 2
> s: `ping 192.168.1.99: request timed out` — the 200-tick deadline, Chapter
> 17's "the round trip has a deadline.")

## UDP: the connectionless datagram

UDP is "send a datagram to (ip, port); the kernel *tries*; there is no
handshake, no order, no retransmit, no flow control." It is the *simplest*
socket, and the right place to *learn* the socket API (Chapter 20) before
TCP's state machine.

The UDP header is 8 bytes (Appendix B): `sp, dp, len (incl. header), csum`.

**Send** (`do_send`, the `SOCK_DGRAM` branch):

```cpp
if (s->type == SOCK_DGRAM) {
    if (!s->raddr) return -E_NOTCONN;
    if (!s->lport) s->lport = (u16)net.new_ephemeral();
    UdpHdr h{};
    h.sp = s->lport;
    h.dp = s->rport;
    h.len = (u16)(8 + n);
    h.csum = 0;
    std::vector<u8> pkt(8 + n);
    memcpy(pkt.data(), &h, 8);
    if (n) memcpy(pkt.data() + 8, data, n);
    h.csum = l4_cksum(PROTO_UDP, net.ip, s->raddr, 8 + n, pkt.data(), 8);
    memcpy(pkt.data() + 6, &h.csum, 2);
    net.ip_output(s->raddr, pkt.data(), (u32)pkt.size(), PROTO_UDP);
    return (s64)n;
}
```

- **No connection.** There is no `state == ESTABLISHED` to check — just
  "do I have a destination (`raddr`)?". A UDP socket *connects* by *setting
  `raddr`/`rport`* (Chapter 20's `sc_connect`, DGRAM branch: it just stores
  them, no handshake).
- **Ephemeral source port.** If the socket has no source port, *allocate
  one* (`new_ephemeral`, Chapter 17's `1024..0x7FFF` counter) — the
  (src port, dst port, src ip, dst ip) *4-tuple* is what makes a "UDP
  connection" unique even without a handshake.
- **Fire and forget.** Build the 8-byte header + payload, checksum,
  `ip_output`, *return `n` immediately*. The *reply* (if any) is a *separate*
  datagram that arrives *later*, on a *tick*, into the *receive* path.

**Receive** (`udp_input`):

```cpp
void NetStack::udp_input(const u8* p, u32 len) {
    if (len < 8) return;
    UdpHdr h; memcpy(&h, p, 8);
    u16 dlen = h.len;
    if (dlen < 8 || dlen > len) return;
    Socket* s = nullptr;
    for (auto* s2 : socks)
        if (s2->type == SOCK_DGRAM && s2->lport == h.dp) s = s2;
    if (!s) { dropped++; return; }
    if (dlen > 8)
        s->rx.insert(s->rx.end(), p + 8, p + dlen);
    if (s->wait_rd && s->wait_rd->state == TASK_BLOCKED) {
        k->wake_task(s->wait_rd);       // re-runs the blocked recv
        s->wait_rd = nullptr;
    }
}
```

- **Route by *port*.** Find the socket whose `lport == h.dp` (the *dest
  port*). No socket on that port → `dropped++` (the datagram is *gone* —
  UDP has no "deliver to a default," no ICMP "port unreachable" in our sim).
- **Buffer it.** Append the payload to `s->rx`.
- **Wake a blocked reader.** If a task is blocked in `recv` on this socket
  (`s->wait_rd`), wake it (the `recv` re-runs, Chapter 5/20).

And the *receive* syscall (`do_recv`, DGRAM path):

```cpp
s64 Kernel::do_recv(Task* t, Socket* s, u8* buf, u32 n) {
    if (s->closed) return -E_NOTCONN;
    if (!s->rx.empty()) {
        u32 cnt = std::min<u32>(n, (u32)s->rx.size());
        memcpy(buf, s->rx.data(), cnt);
        if (s->type == SOCK_DGRAM)
            s->rx.clear();                    // datagram semantics: consume all
        else {
            s->rx.erase(s->rx.begin(), s->rx.begin() + cnt);
            s->rx_off += cnt;
        }
        return (s64)cnt;
    }
    if (s->type == SOCK_STREAM && s->eof) return 0;
    s->wait_rd = t;
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_SOCKET;
    t->block_key = (u64)s;
    return File::FILE_BLOCK;
}
```

The *datagram* rule: a `recv` on a UDP socket *consumes the whole buffered
datagram* (`s->rx.clear()`), not `min(n, size)` bytes. (A *stream* `recv`
consumes `n` bytes and keeps the rest — that's the "byte stream vs.
message" difference, and it's why a UDP `recv` gets *one message* per call.)
If nothing is buffered (and it's not a closed stream), *block* (`BLK_SOCKET`)
until `udp_input` delivers a datagram.

> **Design decision. UDP *drops* rather than *errors* on no receiver.** If
> no socket is bound to the destination port, `udp_input` does `dropped++`
> and *silently* discards the datagram — it does *not* send an ICMP
> "port unreachable" back to the sender. A real UDP *would* (the sender's
> next `send` would get an `ECONNREFUSED` via the ICMP). We omit that
> because the *remote host* (the only peer) always has the *right* port
> bound (port 7, the echo service), so the "no receiver" case never arises
> in our traffic; and building the ICMP-error → `send`-error plumbing is a
> complexity we don't need. The honest accounting: **our UDP can *lose* a
> datagram (chaos) or *drop* it (no receiver), and the *sender never
> knows*** — that is *exactly* what UDP means, and it is the reason TCP
> (Chapter 19) exists.

## The `udpecho` program

`udpecho` (programs.cpp) is the minimal UDP client — socket, connect, send,
recv, print:

```cpp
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
```

The *server* (the remote host, net_remote.cpp) echoes *port 7* (the classic
"discard" service):

```cpp
case PROTO_UDP: {
    ...
    if (uh.dp == 7) {                  // discard/echo service
        u32 plen = dlen - 8;
        std::vector<u8> dgram(8 + plen, 0);
        UdpHdr eh{};
        eh.sp = 7; eh.dp = uh.sp; eh.len = dlen; eh.csum = 0;
        memcpy(dgram.data(), &eh, 8);
        memcpy(dgram.data() + 8, l4 + 8, plen);
        u16 c = l4_cksum(PROTO_UDP, ip, src, dlen, dgram.data(), 8);
        memcpy(dgram.data() + 6, &c, 2);
        udp_echoes++;
        tx(src, dgram.data(), (u32)dgram.size(), PROTO_UDP);
    }
    break;
}
```

It *reflects* the datagram: same payload, *swapped* ports (`sp=7, dp=the
client's ephemeral port`), recomputed checksum, sent *back to the source*.
So `udpecho hello` sends a datagram to (192.168.1.2, 7), the remote host
echoes it, and the client's `recv` gets `hello` back.

> **Run it.**
>
> ```
> mini-os:/$ udpecho hello
> echo from 192.168.1.2:7: hello
> mini-os:/$ udpecho the quick brown fox
> echo from 192.168.1.2:7: the quick brown fox
> ```
>
> (One datagram out, one back — *two* frames on the wire, no handshake.
> `netstat` afterward shows `remote host: ... udp-echo 1` (the peer's
> counter) and our `frames tx/rx` up by the echo pair. Now run it with the
> cable in `chaos` mode (the test harness can set `cable.chaos = true`):
> the datagram may be *lost*; `udpecho` then blocks in `recv` *forever*
> (UDP has no timeout, no retransmit) — which is the *motivation* for TCP.)

> **Your move.**
> 1. Why does `do_send` (DGRAM) *allocate an ephemeral source port* if the
>    socket has none, but a *stream* socket's source port is decided at
>    *connect* time (Chapter 19/20)? (`UDP` has no handshake, so there's no
>    "peer picks a port" step — the *sender* must invent its own source
>    port to make the 4-tuple unique. A `TCP` client's source port is also
>    ephemeral, but it's assigned in `sc_connect` *as part of* the
>    connection setup, because the whole 4-tuple (including the port) is
>    what a connection *is*. Both are "I pick a port"; the *timing*
>    differs because TCP has a *setup* and UDP doesn't.)
> 2. The remote host's UDP echo *swaps* `sp`/`dp`. Why can't it just *copy*
>    the incoming header verbatim and send it back? (Because the *reply*
>    must be *addressed to the client*: the original had `dp = 7` (the
>    server's port) and `sp = the client's ephemeral port`. If you echoed
>    it verbatim, the reply would go *back to port 7* (the server) — a
>    self-loop. Swapping makes `dp = the client's port`, so the reply
>    reaches the *client's* socket. The checksum must be recomputed too,
>    because `sp`/`dp` (and the `src`/`dst` IP pseudo-header) changed.)
> 3. `udpecho` blocks in `recv` with no timeout. In `chaos` mode, a lost
>    datagram means `udpecho` *never* returns. What would you add to make it
>    robust (without turning it into TCP)? (A *timer* on the `recv`: a
>    `BLK_NAP`-style deadline that, if it fires before the datagram, makes
>    `recv` return a "timeout" error so the program can *re-send* (an
>    application-level retransmit). That is the "add a timeout + retry"
>    pattern — which is *exactly* what TCP's `retx_deadline` (Chapter 19)
>    does, but at the *protocol* layer instead of the *application*.)

Next: [Chapter 19 — TCP](ch19-tcp.html).
