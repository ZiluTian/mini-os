# Chapter 19 — TCP

UDP said "maybe." TCP says "it *arrived*, in *order*, or I'll send it
*again*." This chapter builds the *reliable* protocol: the **handshake**
(SYN/SYN-ACK/ACK), the **sequence/acknowledge** accounting (how a receiver
knows a segment is *in order*, *duplicate*, or *out of order*), the
**retransmission timer** (how a lost segment is *recovered*), and the
**close** (FIN). It is the most stateful subsystem in the OS, and the one
where the simulation's *loss* (Chapter 17's `chaos`) finally matters.

## Why TCP, and what "reliable" means

UDP's failure modes (Chapter 18): a datagram can be *lost* (chaos), and the
sender *never knows*. A file transfer over UDP is "send 1000 datagrams,
pray." TCP fixes this with *three* mechanisms, and we build them in order:

1. **A handshake** — the client and server *agree* to talk before any data
   flows (so both sides have the *other's* address and a *starting
   sequence number*).
2. **Sequence numbers + acknowledgements** — every byte has a number; the
   receiver ACKs what it has; the sender *knows* which bytes are
   confirmed. A *lost* segment is detected by "I sent up to N, but the last
   ACK is still M < N" and *retransmitted.*
3. **A close** — an ordered *FIN* (end-of-data) so both sides know when the
   data is *done* (not just "no more packets for a while").

The *state* a connection goes through (a `TcpConn`'s `state`, Appendix B):

```
      connect()                        incoming SYN (listener)
  [new] --SYN--> 2 SYN_SENT --SYN-ACK--> 3 SYN_RCVD
                   |                       |  (final ACK)
                   | (RST / retransmit     v
                    |  exhausted)       4 ESTABLISHED  <--- data flows
                   v                       |   ^
               (free)        our FIN ---> 6 CLOSING   |
                                     ^   |            |  peer FIN
              5 FIN_RCVD ------------+   |            v
              (we got their FIN)      |   |     7 DONE (free_conn)
              our FIN -> 6 CLOSING ---+   |
```

(`1 LISTEN` is the *listener's* state, below; `7 DONE` = "free me." The
remote host's *server* uses a subset: `1 SYN_RCVD, 6 CLOSING, 7` — it
never enters `ESTAB` at all, it just serves in-order data.)

## The header and the flags

Our TCP header is *shrunk* for the simulation (16 bytes vs. the real 20 —
no window, no options; Appendix B has the exact layout):

```cpp
struct TcpHdr {                      // 16 bytes (window shrunk for the sim)
    u16 sp, dp;
    u32 seq, ack;
    u8 off;                          // dataoff<<4
    u8 flags;
    u16 csum;                        // wire offset 14
};
static_assert(sizeof(TcpHdr) == 16, "TCP header must be 16 bytes");
constexpr u8 TH_FIN = 1, TH_SYN = 2, TH_RST = 4, TH_PSH = 8, TH_ACK = 0x10;
```

- **`seq` / `ack`.** The *sequence number* of this segment's *first byte*
  (`seq`), and the *next byte we expect* from the peer (`ack`). These two
  32-bit counters are the *entire* reliability mechanism.
- **`flags`.** `SYN` (handshake start), `ACK` (this segment carries an
  ack), `FIN` (end of our data), `RST` (abort), `PSH` (delivery hint — we
  carry it but the sim doesn't act on it).
- **No window field.** A real TCP header has a 16-bit *receive window*
  (flow control). Ours omits it: the receiver is *always* "ready" (it
  buffers into `sock->rx` and ACKs every in-order segment). The *only*
  flow control is "the sender retransmits until ACKed" — which is fine for
  a simulation whose transfers are small (Chapter 23 revisits the window as
  a "what the sim doesn't do").

> **Design decision. *Shrink the header*, keep the *semantics*.** A real
> TCP header is 20 bytes (with `window`, `urgptr`, `options`). We drop the
> window/options to 16 bytes, but keep the *load-bearing* fields: `seq`,
> `ack`, `flags`. The *state machine* (handshake, in-order/dup/out-of-order,
> retransmit, FIN) is *identical* in shape to real TCP — it just doesn't do
> flow control or fast retransmit. This is the "build the *idea* at the
> *scale* we need" choice again (the 262 KB file, Chapter 15; the 2 MB
> kernel heap, Chapter 9): the *structure* is real, the *capacity* is
> bounded, and the bounded parts are *named* (so Chapter 23 can list them).

## The `TcpConn`: one connection, one state machine

Each *connection* (a 4-tuple: lip, lport, rip, rport) is a `TcpConn`:

```cpp
struct TcpConn {
    u32 lip = 0, rip = 0;
    u16 lport = 0, rport = 0;
    int state = 0;                  // 1 LISTEN 2 SYN_SENT 3 SYN_RCVD 4 ESTAB 5 FIN_RCVD 6 CLOSING 7 DONE
    u32 iss = 0, irs = 0;
    u32 snd_nxt = 0, snd_una = 0, rcv_nxt = 0;
    Socket* sock = nullptr;         // user socket (listener conns: null until accepted)
    bool is_listener = false;
    TcpConn* listener = nullptr;    // SYN_RCVD conns: the listener that spawned them
    int accept_fd = -1;             // fd handed to the accepted socket's owner
    // retransmission
    std::vector<u8> retx;
    u32 retx_seq = 0;
    bool retx_fin = false;
    u64 retx_deadline = 0;
    int retx_n = 0;
    u64 created_tick = 0;
};
```

The *counters* are the heart:

- **`snd_nxt`** — the sequence number of the *next* byte we'll *send*.
- **`snd_una`** — the first byte we've *sent but not yet ACKed* (the
  "unacknowledged" floor). When an ACK arrives with `ack > snd_una`, we
  advance `snd_una` to it (those bytes are *confirmed*).
- **`rcv_nxt`** — the next byte we *expect to receive*. A segment with
  `seq == rcv_nxt` is *in order*; `seq < rcv_nxt` is a *duplicate*;
  `seq > rcv_nxt` is *out of order* (a gap).
- **`iss` / `irs`** — our *Initial Sequence Number* (chosen at connect) and
  the peer's (learned at SYN). (TCP sequence numbers start at a
  *pseudo-random* value, not 0 — `tcp_rand`, Chapter 17 — so two
  connections with the same 4-tuple at different times don't
  cross-contaminate stale segments.)

And the *retransmission* fields: `retx` (the *last* data/FIN segment we
sent, kept a copy), `retx_seq` (its sequence number), `retx_deadline`
(when the RTO fires), `retx_n` (how many times we've retransmitted).

## The handshake: `connect` → SYN → SYN-ACK → ACK

**Client** (`sc_connect`, the stream branch):

```cpp
if (!s->lport) { s->lport = (u16)net.new_ephemeral(); s->laddr = net.ip; }

TcpConn* c = new TcpConn();
c->k = this; c->net = &net;
c->lip = net.ip;
c->lport = s->lport;
c->rip = ip;
c->rport = port;
c->state = 2;                            // SYN_SENT
c->iss = tcp_rand((u32)tick_ ^ port ^ (u32)t->pid);
c->snd_nxt = c->iss;
c->rcv_nxt = 0;
c->sock = s;
c->created_tick = tick_;
s->conn = c;
net.conns.push_back(c);
net.tcp_segment(c, nullptr, 0, true, false, false);   // SYN

// Loopback is delivered synchronously (ip_output -> ip_input), so the
// whole handshake may already be complete before we can start waiting.
if (c->state >= 4) return SResult{0, nullptr};

s->wait_ct = t;
t->state = TASK_BLOCKED;
t->block_reason = BLK_CONNECT;
t->block_key = (u32)0;
return SResult{SC_BLOCKED, nullptr};
```

- **Ephemeral source port.** `new_ephemeral` (Chapter 17: a `1024..0x7FFF`
  counter). The 4-tuple is now unique.
- **`iss = tcp_rand(...)`.** A *pseudo-random* initial sequence (seeded by
  tick + port + pid, so it's *deterministic* for a test but *varies* per
  connection). `snd_nxt = iss`.
- **Send the SYN** (`tcp_segment(c, nullptr, 0, syn=true, ...)` — a
  *header-only* segment with `TH_SYN`). `tcp_segment` (below) *advances*
  `snd_nxt` for the SYN (a SYN *consumes one sequence number*, even though
  it carries no data — that's why the *next* data byte is `iss + 1`).
- **Block** (`BLK_CONNECT`) until the handshake completes.
- **The loopback shortcut.** If we're connecting to *ourselves*
  (127.x, rewritten to our ip in `ip_output`), the SYN is delivered
  *synchronously* (Chapter 17), so the SYN-ACK and final ACK may have
  *already* run by the time we get here — `if (c->state >= 4) return 0;`
  (the connection is *already established*; don't block). This is why
  `httpd` + `wget` to `127.0.0.1` work *in the same process* (Chapter 20).

> **Pitfall we hit — a *re-entrant* `connect` after `-EINTR`.** `connect`
> blocks (`BLK_CONNECT`). A signal (Ctrl+C) *interrupts* it (`-EINTR`,
> Chapter 4/13), and the *program* (or a test) *retries* `connect` on the
> *same* socket. The first version, on retry, *created a second* `TcpConn`
> (state `SYN_SENT`) for the *same* socket — now *two* connections for one
> socket, the *second* with a *new* ephemeral port, and the *first*
> connection's SYN-ACK (arriving for the *original* 4-tuple) had no
> matching *live* connection to complete (the socket's `conn` now pointed
> at the *second*). The result: a *hang* — the first handshake was
> orphaned, the second was a *different* 4-tuple the server had never
> seen. The fix is the *re-entrant* guard at the top of the stream
> `connect`:
> ```cpp
> // re-entrant connect (retry after -EINTR): a handshake may already be
> // in flight on this socket
> if (s->conn) {
>     if (s->conn->state == 2) {                    // SYN_SENT: wait again
>         s->wait_ct = t;
>         t->state = TASK_BLOCKED; ...
>         return SResult{SC_BLOCKED, nullptr};
>     }
>     if (s->conn->state >= 4) return SResult{0, nullptr};   // established
>     return SResult{-(s64)E_NOTCONN, nullptr};
> }
> ```
> **A *blocking* syscall that is *interrupted* must be *re-entrant*:
> re-entering it on the same object must *resume* the in-flight operation,
> not *start a new one.*** The "is there already a `SYN_SENT` connection
> on this socket?" check is the "resume, don't restart" rule. (This is the
> same discipline as `sc_waitpid`'s "a zombie already collected?" — *idempotent
> re-entry*, Chapter 13.)

**Server.** A *listener* is a `TcpConn` with `is_listener = true`,
`state = 1 (LISTEN)`, created by `sc_listen` (Chapter 20):

```cpp
TcpConn* L = new TcpConn();
L->lip = net.ip; L->lport = s->lport;
L->state = 1;                            // LISTEN
L->is_listener = true;
L->sock = s;
net.conns.push_back(L);
```

When a *SYN* arrives for the listener's port (`tcp_input`, the "no
existing conn" path):

```cpp
TcpConn* c = find_conn(ip, h.dp, src_ip, h.sp);
if (!c) {
    TcpConn* L = find_listener(h.dp);
    if (L && (fl & TH_SYN)) {
        // new connection: SYN -> SYN-ACK
        c = new TcpConn();
        c->k = k; c->net = this;
        c->lip = ip; c->lport = h.dp; c->rip = src_ip; c->rport = h.sp;
        c->state = 3;                    // SYN_RCVD
        c->listener = L;
        c->iss = tcp_rand((u32)k->ticks() ^ h.sp);
        c->snd_nxt = c->iss;
        c->rcv_nxt = h.seq + 1;          // we expect the client's data at iss+1
        c->created_tick = k->ticks();
        conns.push_back(c);
        tcp_segment(c, nullptr, 0, true, false, true);   // SYN-ACK
        return;
    }
    // unsolicited: RST
    ...
}
```

- **SYN-ACK.** A *new* `TcpConn` (state `3 SYN_RCVD`) is created, `rcv_nxt
  = h.seq + 1` (we've "received" the client's SYN, so its *first data*
  byte will be `iss+1`), and a *SYN-ACK* is sent (a `tcp_segment` with
  `syn=true, ack=true`). The client's *final ACK* (state `2 → 4`, below)
  completes the handshake.
- **Unsolicited** (a SYN with *no* listener, or data to a *closed* port):
  send a *RST* (abort) — the peer's `connect` gets `-E_CONNREFUSED`.

**Client completes** (`tcp_input`, state `2 SYN_SENT`):

```cpp
case 2: {  // SYN_SENT: expect SYN-ACK
    if ((fl & TH_SYN) && (fl & TH_ACK) && h.ack == c->snd_nxt) {
        c->irs = h.seq;
        c->rcv_nxt = h.seq + 1;
        c->state = 4;
        tcp_segment(c, nullptr, 0, false, false, true);  // final ACK
        if (c->sock) {
            Socket* s = c->sock;
            if (s->wait_ct && s->wait_ct->state == TASK_BLOCKED) {
                s->wait_ct->pending = SResult{0, nullptr};
                k->wake_task(s->wait_ct);
                s->wait_ct = nullptr;
            }
        }
        socket_established(c);
    }
    return;
}
```

The SYN-ACK must *ACK our SYN* (`h.ack == c->snd_nxt`, which is `iss + 1`
after the SYN consumed one). Then: `irs = h.seq` (the peer's initial
sequence), `rcv_nxt = h.seq + 1`, `state = 4 (ESTABLISHED)`, *send the
final ACK*, *wake the blocked `connect`* (with `0` = success), and
`socket_established` (which, for a *client*, is a no-op — the socket is
already `s->conn`; for a *server* accept, it creates the *accepted* socket,
Chapter 20).

> **Design decision. *SYN and FIN each consume one sequence number.*** Look
> at `tcp_segment`: `if (syn) c->snd_nxt++; c->snd_nxt += len; if (fin)
> c->snd_nxt++;`. A SYN (and a FIN) *increments* `snd_nxt` *even though it
> carries no data*. This is *real* TCP behavior: SYN and FIN are *control
> events* that occupy a sequence number, so the *data* sequence space is
> "offset" by them. It matters for the *ACK arithmetic*: the client's final
> ACK has `ack = server_iss + 1` (the SYN consumed one), and a peer's FIN
> makes our `rcv_nxt` advance by `1` *plus* any data. **If you model SYN/FIN
> as "zero-length data," the ACK numbers come out one off** — the
> "SYN consumes a sequence number" rule is the whole reason `h.ack ==
> c->snd_nxt` (not `c->snd_nxt - 1`) is the right handshake check.

## The data path: in-order, duplicate, out-of-order

This is the *core* of reliability. Every *established* segment is checked
against `rcv_nxt` (`tcp_input`, after the state machine):

```cpp
// data path
if (h.seq == c->rcv_nxt) {
    if (dlen) {
        if (c->sock) {
            c->sock->rx.insert(c->sock->rx.end(), data, data + dlen);
            if (c->sock->wait_rd && c->sock->wait_rd->state == TASK_BLOCKED) {
                c->sock->wait_rd->pending = SResult{0, nullptr};
                k->wake_task(c->sock->wait_rd);
                c->sock->wait_rd = nullptr;
            }
        }
        c->rcv_nxt += dlen;
    }
    if (fl & TH_FIN) {
        c->rcv_nxt++;
        c->state = (c->state == 6) ? 7 : 5;
        socket_eof(c);
    }
    if (dlen || (fl & TH_FIN) || (fl & TH_SYN))
        tcp_segment(c, nullptr, 0, false, false, true);  // ACK
} else if (h.seq < c->rcv_nxt) {
    tcp_segment(c, nullptr, 0, false, false, true);      // duplicate: pure ACK
} else {
    // out of order: NACK by acking current position
    tcp_segment(c, nullptr, 0, false, false, true);
}
```

- **In order** (`h.seq == rcv_nxt`). *Append* the data to `sock->rx`, *wake*
  a blocked `recv`, *advance* `rcv_nxt`. If it's also a *FIN*, advance
  `rcv_nxt` by one more (the FIN's sequence number) and move to
  `FIN_RCVD`/`DONE`. Then **send an ACK** (a header-only segment with
  `ack = rcv_nxt`). *This ACK is the "I've got up to here" signal* the
  sender's retransmit logic waits for.
- **Duplicate** (`h.seq < rcv_nxt`). We've *already* received these bytes
  (the sender *retransmitted* because our *earlier* ACK was lost). We
  *don't* re-append (that would *corrupt* the stream) — we just *re-ACK*
  (so the sender can *finally* advance `snd_una` and stop retransmitting).
- **Out of order** (`h.seq > rcv_nxt`). There's a *gap* (we're missing the
  bytes up to `rcv_nxt`). We *don't* buffer the late segment (no
  reordering buffer, Chapter 23) — we **NACK by *re-ACKing our current
  position*** (`ack = rcv_nxt`). The sender sees "the last ACK is still
  `rcv_nxt`" and *retransmits from `rcv_nxt`* — which *fills the gap*, and
  the (now-in-order) segment is accepted on its *next* arrival. (The
  *out-of-order* segment we just got is *discarded*; it'll be *resent* in
  order.)

> **Design decision. *NACK by re-ACKing*, not by buffering.** Real TCP has
> a *receive reorder buffer* (it holds the out-of-order segment and, when
> the gap fills, delivers it). We *don't*: an out-of-order segment is
> *dropped*, and we *re-ACK* the current position, forcing the sender to
> *retransmit* the *missing* (earlier) segment. The *trade*: we might
> *receive a segment twice* (the out-of-order one, then the retransmitted
> in-order one) — but we *deduplicate* by `seq` (the `h.seq < rcv_nxt`
> branch). The *benefit*: no reorder buffer, no "when is the gap filled?"
> logic, and the *sender's* retransmit is the *single* recovery path
> (one mechanism, not two). For a simulation whose "out of order" is
> *rare* (chaos *drops* whole frames; it doesn't *reorder*), this is the
> *right* simplification — and it's the *honest* one (the "what the sim
> doesn't do" list, Chapter 23, names it: "no receive reorder buffer;
> out-of-order → retransmit").

## Retransmission: the timer that makes it reliable

The *sender* keeps a copy of the *last* data/FIN segment it sent, and a
*deadline*:

```cpp
void NetStack::tcp_segment(TcpConn* c, const u8* data, u32 len, bool syn, bool fin, bool ack) {
    ... build the segment, checksum, ip_output ...
    seg_tx++;
    if (len || fin) {
        c->retx = pkt;
        c->retx_seq = h.seq;
        c->retx_fin = fin;
        c->retx_deadline = k->ticks() + 5;        // RTO = 50 ms
        c->retx_n = 1;
    }
}
```

Only *data* and *FIN* segments are retransmit-eligible (`if (len || fin)`)
— a *pure ACK* is never retransmitted (it's a *response*, not a *request*;
if the *peer* needs it, *they* retransmit). When the *last* data segment
is sent, `retx_deadline = now + 5` ticks (an **RTO** of 50 ms — a fixed
value, no *adaptive* RTO, Chapter 23) and `retx_n = 1`.

Every tick, `on_tick` checks the *un-ACKed* segment against its deadline:

```cpp
// TCP retransmit
for (auto* c : conns) {
    if (c->retx_n > 0 && k->ticks() > c->retx_deadline) {
        retrans++;
        // resend the same segment (re-checksum: the stored copy has the
        // old csum field, which must not take part in the new sum)
        std::vector<u8> pkt = c->retx;
        u32 plen = (u32)pkt.size() - 16;
        u16 zero = 0;
        memcpy(pkt.data() + 14, &zero, 2);
        TcpHdr h{};
        memcpy(&h, pkt.data(), 16);
        h.seq = c->retx_seq;
        h.ack = c->rcv_nxt;
        h.csum = l4_cksum(PROTO_TCP, c->lip, c->rip, plen, pkt.data(), 16);
        memcpy(pkt.data() + 14, &h.csum, 2);
        ip_output(c->rip, pkt.data(), (u32)pkt.size(), PROTO_TCP);
        c->retx_deadline = k->ticks() + 5;
        c->retx_n++;
        if (c->retx_n > 6) {                   // give up
            if (c->sock) {
                Socket* s = c->sock;
                if (s->wait_ct) { s->wait_ct->pending = SResult{-(s64)E_TIMEDOUT, nullptr}; k->wake_task(s->wait_ct); s->wait_ct = nullptr; }
                if (s->wait_rd) { s->wait_rd->pending = SResult{-(s64)E_TIMEDOUT, nullptr}; k->wake_task(s->wait_rd); s->wait_rd = nullptr; }
            }
            free_conn(c);
        }
    }
}
```

- **The RTO fires** (`now > retx_deadline` and `retx_n > 0`): *retransmit*
  the stored segment (`retrans++`). Note the *re-checksum* (Chapter 17's
  pitfall: zero the old `csum` field before recomputing) and the *updated*
  `ack` (`h.ack = c->rcv_nxt` — the *current* expected, not the stale one
  in the stored copy). Then *extend* the deadline (`now + 5`) and
  `retx_n++`.
- **An ACK cancels it.** In `tcp_input`, the ACK bookkeeping:
  ```cpp
  if (fl & TH_ACK) {
      if (h.ack > c->snd_una) c->snd_una = h.ack;
      if (c->retx_n > 0 && h.ack > c->retx_seq) c->retx_n = 0;
  }
  ```
  When an ACK arrives that *covers* the retransmitted segment
  (`h.ack > retx_seq`), `retx_n = 0` — the timer is *cancelled* (no more
  retransmits for that segment). (And `snd_una` advances, so the
  "unacknowledged" floor is current.)
- **Give up after 6.** `retx_n > 6` → the peer is *gone* (or the cable is
  cut). *Wake* any blocked `connect`/`recv` with `-E_TIMEDOUT` and
  `free_conn`. So a *dead* peer surfaces as a *timeout error* (not a
  hang), after ~6 × 50 ms = 300 ms of retransmits.

> **Design decision. *One* outstanding data segment, *fixed* RTO, *6*
> retries.** Real TCP pipelines *many* un-ACKed segments (the *window*),
> uses an *adaptive* RTO (measured RTT + variance), and has *fast
> retransmit* (3 duplicate ACKs trigger a retransmit *before* the timer).
> We have *one* outstanding segment (`retx` is a *single* copy, not a
> queue), a *fixed* RTO (5 ticks), and *no* fast retransmit (we wait for
> the timer). The *consequence*: our throughput is *1 segment / RTT*
> (no pipelining) — but the *reliability* is *complete* (every segment is
> ACKed or retransmitted until it succeeds or we give up). For a
> simulation whose transfers are a *few KB* (Chapter 20's HTTP page), 1
> segment/RTT is *fine*, and the *single-outstanding-segment* model makes
  the state machine *traceable by hand* (a test can *predict* the exact
  retransmit count for a given `chaos_pct`). The "what the sim doesn't do"
  list (Chapter 23) names all three: "no pipelining (window=1), no adaptive
  RTO, no fast retransmit."

## The close: FIN

A *graceful* close is a *FIN* (end-of-data) in *each* direction:

```cpp
void NetStack::close_socket(Socket* s) {
    if (s->closed) return;
    s->closed = true;
    ... unblock waiters ...
    if (s->type == SOCK_STREAM) {
        if (s->conn) {
            if (s->conn->state == 4 || s->conn->state == 5) {
                tcp_segment(s->conn, nullptr, 0, false, true, false);  // FIN
                s->conn->state = 6;
            }
        } else { ... listener teardown ... }
    }
    free_socket(s);
}
```

- **We close.** `close(fd)` → `close_socket` → if the connection is
  `ESTABLISHED` (4) or `FIN_RCVD` (5), send a *FIN* (`tcp_segment` with
  `fin=true` — which *advances* `snd_nxt` by one, the FIN's sequence
  number) and move to `6 CLOSING`.
- **We get their FIN.** In the *data path* (above): `if (fl & TH_FIN) {
  c->rcv_nxt++; c->state = (c->state == 6) ? 7 : 5; socket_eof(c); }`. If
  we were `ESTABLISHED` (4) → `5 FIN_RCVD` (we *still* owe them a FIN); if
  we were already `CLOSING` (6, we sent our FIN) → `7 DONE` (both FINs
  exchanged) and `free_conn`. `socket_eof` sets `sock->eof = true` and
  wakes a blocked `recv` with `0` (EOF — `recv` returns 0, Chapter 18's
  `do_recv` `if (s->type == SOCK_STREAM && s->eof) return 0;`).
- **Cleanup.** A `CLOSING` (6) connection that *never* sees the peer's FIN
  (the peer *crashed*) is *reaped* by `on_tick` (`if (c->state == 6 &&
  ticks - created_tick > 1000) free_conn(c)`). And a connection that
  *reaches* `7 DONE` is freed *immediately* (`if (c->state == 7)
  free_conn(c)` at the end of `tcp_input`).

The *remote host's* server-side close (net_remote.cpp) is the *other*
half: after it serves a response (HTTP, Chapter 20), it sends `FIN` and
goes to `CLOSING`; `on_tick` moves `CLOSING → DONE` after 5 ticks, and
`DONE` connections are *deleted*. (The remote host *never retransmits* —
its server logic is "send once, and if the *client* (us) drops a frame,
*we* retransmit" — the *client* is the reliable side, Chapter 23.)

## The whole exchange, traced

`wget` (Chapter 20) connects to the remote host's port 80. Here's the
*entire* TCP exchange (segments are `[flags, seq, ack]`; `C.iss` and
`S.iss` are the two initial sequences):

```
CLIENT (wget)                          SERVER (remote :80)
   |  [SYN,    seq=C.iss]  --SYN-->      |   (listener :80)
   |                                     |  new conn, SYN_RCVD
   |  <--SYN-ACK  [SYN+ACK, seq=S.iss,  |
   |                ack=C.iss+1]        |
   |  [ACK,    seq=C.iss+1, ack=S.iss+1]--  (ESTABLISHED, both)
   |                                     |
   |  [PSH+ACK, "GET / HTTP/1.0..."] -- |  (in-order: append, ACK)
   |  <--ACK    [ack=+len]             |
   |                                     |  http_serve: body
   |  <--[PSH+ACK, "HTTP/1.0 200 OK..."]|
   |  [ACK, ...] --                    |
   |  <--[FIN,  seq=S.iss+1+bodylen]   |  (server done)
   |  [ACK, ...] --                    |   CLOSING
   |  (wget: recv -> 0 EOF, close)      |
   |  [FIN, ...] --                    |
   |  <--[ACK, ...]                    |   DONE (free)
```

Every *data* segment is *ACKed*; a *lost* data segment (chaos) is
*retransmitted* by the *client* (its `retx` timer); a *lost ACK* is
*healed* by the client's *retransmit* (the server *re-ACKs* the duplicate,
`h.seq < rcv_nxt`). The *only* way the transfer *fails* is *6* retransmits
with *no* ACK (a *dead* peer) — which surfaces as `-E_TIMEDOUT`.

> **Run it.** (The *full* `httpd`/`wget` demo is Chapter 20; here we just
> *watch the TCP counters.*) Start `httpd` in the background, `wget` a page,
> then:
>
> ```
> mini-os:/$ netstat
> eth0 192.168.1.1 (52:54:00:00:00:01)
>   frames: tx 24 rx 26 | bytes: tx 3012 rx 3180
>   tcp: tx 14 rx 12 retrans 0 dropped 0
>   sockets 2 conns 1 arp entries 1
>   remote host: icmp 0 udp-echo 0 http 1
> ```
>
> (`conns 1` = the live connection during the transfer; `http 1` = the
> remote host served one page. The `chaos` flag is waiting for you:
> Chapter 21 ends with an exercise that sets `cable.chaos = true` before
> a transfer and reruns it. The test you write will *fail* — and
> diagnosing *which* lost frame it fails on is the lesson. "Reliable
> under loss" has edges, and the test suite is how you find them.)

> **Your move.**
> 1. Trace the *sequence numbers* through the handshake, given `C.iss =
>    1000` and `S.iss = 5000`. What are `seq`/`ack` on: the SYN, the
>    SYN-ACK, the final ACK, and the *first data* segment (20 bytes)?
>    (SYN: `seq=1000, ack=0`. SYN-ACK: `seq=5000, ack=1001` (the SYN
>    consumed one). Final ACK: `seq=1001, ack=5001`. First data (20 bytes):
>    `seq=1001, ack=5001`. After the server ACKs it: `ack=1021`.)
> 2. A data segment with `seq=1001` (20 bytes) is *lost* (chaos). The client
>    retransmits at the RTO. The server receives the *retransmit*. What does
>    the server's data path do, and what `seq`/`ack` is on the segment it
>    sends back? (The retransmit has `seq=1001`, which *equals* the server's
>    `rcv_nxt` (1001) — it's *in order* (the server never advanced past
>    1001 because the *original* was lost). It *appends* the 20 bytes,
>    `rcv_nxt=1021`, and *ACKs* with `ack=1021`. The client sees
>    `ack=1021 > retx_seq=1001` → `retx_n=0` (timer *cancelled*). *One*
>    retransmit healed the loss.)
> 3. Why does `free_socket` *and* `close_socket` both have a "send FIN if
>    state 4/5" branch — isn't that a *double* FIN? (`close_socket` *sets*
>    the state to 6 *right after* sending the FIN, so when it calls
>    `free_socket` at the end, the state is already 6 (not 4/5) and
>    `free_socket`'s branch is *skipped*. The *two* branches cover *two
>    different* call paths: `close_socket` (a *user* `close` on a
>    connected socket) vs. `free_socket` (e.g. a socket being *reaped*
>    without an explicit close). The `state == 4 || state == 5` guard is
>    the "only send *one* FIN" idempotency — the state *transition* is the
>    guard, not the code path.)

Next: [Chapter 20 — Sockets, httpd & wget](ch20-sockets-httpd-wget.html).
