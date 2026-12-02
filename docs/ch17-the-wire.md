# Chapter 17 — The wire

Up to here the OS has talked to exactly two things: the *console* (your
keyboard) and the *disk*. This part adds a third, and the biggest:
**another machine.** We build the network in the same honest order a real
stack is built — from the wire up:

```
L5  sockets        (the API programs use)            ch20
L4  TCP / UDP / ICMP (the protocols)                 ch18-19
L3  IPv4 + ARP     (packets & "who has this address")ch17
L2  Ethernet frame (the envelope on the wire)        ch17
L1  the cable      (1 tick, maybe a loss)            ch17
```

This chapter builds L1–L3: the cable, the frames, the checksums, ARP, and
IPv4. By the end, `192.168.1.1` can *deliver a byte to* `192.168.1.2` —
and the next two chapters make that interesting.

## The machine: two NICs, one cable

Boot (Chapter 4) wires up two machines on a virtual Ethernet cable:

```cpp
// kernel.cpp, boot
nic0.mac = MacAddr::parse("52:54:00:00:00:01");
nic1.mac = MacAddr::parse("52:54:00:00:00:02");
nic0.ip = "192.168.1.1";
nic1.ip = "192.168.1.2";
cable.attach(&nic0);
cable.attach(&nic1);
cable.deliver = [this](Nic* n, const EtherFrame& f) { this->on_net_frame(n, f); };

net.k = this;  net.nic = &nic0;  net.ip  = ip_u32("192.168.1.1");
remote.k = this; remote.nic = &nic1; remote.ip = ip_u32("192.168.1.2");
kprint("[ 0.003] eth0 up: 192.168.1.1/24, remote host 192.168.1.2 on cable\n");
```

- **`nic0` is *ours* (192.168.1.1).** `net` (a `NetStack`) is *our* full
  protocol stack — everything you build in this part, except the socket
  API.
- **`nic1` belongs to the *remote host* (192.168.1.2).** It is a *second
  machine simulated inside our process*: a `RemoteHost` (net_remote.cpp)
  with its own *minimal* stack (Chapter 18–19 show what it does: answer
  ARP, reply to ping, echo UDP, serve one HTTP page). We do *not* run a
  shell on it — it is the *other side of the conversation*, with just
  enough of a stack to be a plausible peer.
- **`cable` is the `VirtualCable`** between them. The `deliver` hook is the
  "wire": when a frame arrives, the kernel's `on_net_frame` routes it —
  to `net` if it came from `nic0` (a remote frame arriving on *our* NIC),
  to `remote` if from `nic1`.

The cable has *two properties that make the stack real* (Chapter 23
revisits both as "what the simulation does and doesn't do"):

```cpp
void VirtualCable::transmit(Nic* from, const EtherFrame& f) {
    for (Nic* n : nics) {
        if (n == from) continue;
        if (chaos && (rand() % 100) < chaos_pct) continue;   // frame lost
        pending.push_back(Wire{n, f});
    }
}

void VirtualCable::flush() {
    std::vector<Wire> q = std::move(pending);
    pending.clear();
    for (auto& w : q) {
        w.to->rx_frames++;
        w.to->rx_bytes += (u64)w.f.payload.size();
        if (deliver) deliver(w.to, w.f);
    }
}
```

- **1-tick latency.** `transmit` *queues* the frame (`pending`); it is
  *delivered* on the *next tick* (`flush`, called from `service_irqs`,
  Chapter 4). A frame is never delivered in the same tick it was sent —
  there is a *round trip*, and the remote host's RTT is 2 ticks (20 ms):
  one tick out, one back. The peer itself answers *synchronously* (its
  `tcp_input` replies the moment the frame is delivered); what takes
  time is the *cable*, not the *machine*. No "I called you, you answered
  instantly" — the network has *time in it.*
- **`chaos` (loss).** When `chaos` is set, each frame is dropped with
  probability `chaos_pct` (default 20%). A *lost* frame is *gone* — the
  only way to recover is to *retransmit* (Chapter 19). The `chaos` flag
  exists for exactly one reason: to make the retransmit timer *testable*
  rather than theoretical. Chapter 21 ends with an exercise that turns it
  on — and the test you write turns out to *fail*. Finding *where* it
  fails (and why) is the point.

> **Design decision. The remote host is a *peer*, not a *test hook*.** It
> is not "a function that returns the right answer." It is a *machine with
> its own protocol stack* (its own ARP answers, its own TCP state, its own
> `on_tick` retransmit-free server logic, its own frame counters). The
> tests assert on *our* stack's behavior *against a plausible peer* — the
> same way a real test would. The cost is that the remote host's stack is
> *simpler* than ours (it never retransmits; it *relies* on our client to
> retransmit, Chapter 19). The benefit is that our stack is *exercised
> honestly*: we build the client's retransmit because the *server* (the
> remote host) drops frames and *we* have to resend.

## L2: the frame

An Ethernet frame is an *envelope*: two MAC addresses and a payload. Ours:

```cpp
struct MacAddr { u8 b[6] = {0}; ... bool is_broadcast() const; ... };

struct EtherFrame {
    MacAddr dst, src;
    std::vector<u8> payload;
};
```

The *payload* starts with a **1-byte protocol tag**, then the L3 packet:

```
[dst MAC 6][src MAC 6][ tag 1 ][ ... L3 packet ... ]
                                       tag 0 = ARP
                                       tag 1 = IPv4
```

```cpp
void NetStack::input_frame(const EtherFrame& f) {
    if (f.payload.empty()) return;
    u8 tag = f.payload[0];
    if (f.dst.is_broadcast() || f.dst == nic->mac) {
        if (tag == 0)      arp_input(f.payload.data() + 1, (u32)f.payload.size() - 1);
        else if (tag == 1) ip_input(f.payload.data() + 1, (u32)f.payload.size() - 1);
    }
}
```

Two rules make L2 work:

- **Addressing.** A NIC accepts a frame only if `dst` is *broadcast*
  (`ff:ff:ff:ff:ff:ff`) or *its own* MAC. (The remote host's `input_frame`
  does the same for *its* MAC.) That is "who is this frame for" at L2.
- **The tag.** The first payload byte tells L3 *what the rest is* (ARP or
  IP). (Real Ethernet uses a 2-byte *EtherType* field in the frame
  header; we fold it into the payload as 1 byte — same idea, fewer bytes.
  Appendix B has the exact layout.)

> **Design decision. The protocol tag lives in the *payload*, not the
> frame header.** Real Ethernet has the EtherType as its own 2-byte field
> in the L2 header. We put a 1-byte tag as `payload[0]` and let L3 start
> at `payload[1]`. It's a simplification (one less header field to
> specify) that keeps the *idea* identical: "the envelope carries a tag
> saying which protocol is inside." The code is a `payload[0]` check and a
> `payload.data() + 1` handoff — trivially readable, and Appendix B's wire
> format matches the code byte-for-byte.

## Checksums: the ones' complement sum

Every L3/L4 header carries a *checksum* so a receiver can detect corruption
(the cable's `chaos` drops whole frames, but a real wire also *flips
bits*; the checksum is the "is this header intact" guard). The algorithm is
the **internet checksum** (RFC 1071): sum 16-bit big-endian words, fold the
carries, take the one's complement.

```cpp
u16 inet_cksum(const u8* p, u32 len, u32 init) {
    u32 sum = init;
    for (u32 i = 0; i + 1 < len; i += 2)
        sum += ((u32)p[i] << 8) | p[i + 1];
    if (len & 1) sum += (u32)p[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (u16)sum;
}

u16 ip_hdr_cksum(const void* hdr, u32 len) {
    u16 c = inet_cksum((const u8*)hdr, len);
    return c ? (u16)~c : 0xFFFF;
}
```

- `inet_cksum` sums 16-bit words (big-endian: `p[i]<<8 | p[i+1]`), folds
  the overflow (`while (sum >> 16)`), and returns the 16-bit sum.
- `ip_hdr_cksum` *complements* it (`~c`). The receiver recomputes the sum
  *over the whole header including the checksum field* — if the header is
  intact, the sum (with the stored `~c` included) folds to `0xFFFF`, i.e.
  the complement is `0`. That is why the sender stores `~sum` and the
  receiver "just sums everything and checks for 0xFFFF" (or, equivalently,
  recomputes and compares, as our code does).

L4 (TCP/UDP/ICMP) adds a twist: the checksum covers the L4 header *and*
payload, **plus a "pseudo-header"** of the IP addresses + protocol + length
(so a corrupted IP `src`/`dst` also invalidates the L4 checksum):

```cpp
u16 l4_cksum(u8 proto, u32 src, u32 dst, u32 total_len, const u8* hdr, u32 hdr_len) {
    u32 sum = inet_cksum(hdr, hdr_len,
                         ((src >> 8) & 0xFFFF) + (src & 0xFFFF) +
                         ((dst >> 8) & 0xFFFF) + (dst & 0xFFFF) + total_len + proto);
    return sum ? (u16)~sum : 0xFFFF;
}
```

The pseudo-header (`src`, `dst`, `total_len`, `proto`) is *seeded into the
initial sum* (`init`), then the L4 bytes are summed on top. Note the
`total_len` differs by protocol (Appendix B): for **TCP/ICMP** it is the
*payload* length; for **UDP** it is the *full datagram* length (including
the 8-byte UDP header) — the `UdpHdr.len` field. A single byte wrong in any
of `src`, `dst`, `proto`, or `len` makes the checksum mismatch and the
packet is dropped (`dropped++`).

> **Pitfall we hit — re-checksumming a *retransmitted* TCP segment.** When
> the retransmit timer fires (Chapter 19), we resend a *stored* segment.
> Its bytes still carry the *original* checksum in `offset 14`. If you
> recompute the checksum over the *whole* segment (header + data) with the
> *old* checksum bytes still in place, you get a *different* (wrong) value
> — because the checksum field is *part of the region being summed*. The
> fix (in `NetStack::on_tick`'s retransmit): **zero the old checksum field
> before recomputing**, then write the new one:
> ```cpp
> std::vector<u8> pkt = c->retx;
> u16 zero = 0;
> memcpy(pkt.data() + 14, &zero, 2);      // blank the old csum
> ... h.csum = l4_cksum(PROTO_TCP, c->lip, c->rip, plen, pkt.data(), 16);
> memcpy(pkt.data() + 14, &h.csum, 2);
> ```
> **A checksum field must be zero (or the *negative* of the rest) when you
> compute it** — you never sum a region that already contains the checksum
> you are trying to compute. (The same is why the *receiver* can sum the
> whole header and expect 0xFFFF: the stored `~sum` is the additive
> inverse of the rest.)

## L3-a: ARP — "who has this IP?"

L3 thinks in *IP addresses* (192.168.1.2). L2 thinks in *MAC addresses*
(52:54:00:00:00:02). To send an IP packet to a host on the *same* cable,
we must first know its MAC. That mapping is **ARP** (Address Resolution
Protocol). The ARP *table* is the cache:

```cpp
struct ArpTable {
    struct Ent { u32 ip; MacAddr mac; u64 expires_tick; };
    std::vector<Ent> t;
    MacAddr* find(u32 ip, u64 now);
    void add(u32 ip, const MacAddr& mac, u64 now, u64 ttl);
};
```

Entries *expire* (`expires_tick`, TTL = 1000 ticks) so a moved host is
re-resolved. The two directions:

**We ask** (`arp_request`) — broadcast a *request* ("who has 192.168.1.2?
Tell 192.168.1.1"):

```cpp
void NetStack::arp_request(u32 ipaddr) {
    u8 req[28];
    u16 op = 1;
    memcpy(req, &op, 2);            // 1 = request
    memcpy(req + 2, nic->mac.b, 6); // sha = our MAC
    memcpy(req + 8, &ipaddr, 4);    // sip = our IP
    memset(req + 14, 0, 6);         // tha = 0 (we don't know their MAC yet)
    memcpy(req + 20, &ipaddr, 4);   // tip = the IP we're asking about
    MacAddr bc{}; memset(bc.b, 0xFF, 6);
    EtherFrame fr;
    fr.dst = bc; fr.src = nic->mac;
    fr.payload.push_back(0);        // ARP tag
    fr.payload.insert(fr.payload.end(), req, req + 28);
    k->cable.transmit(nic, fr);
}
```

**They answer** — the remote host (net_remote.cpp) sees a request for its
IP and replies, *and* we cache the answer *and* learn the requester:

```cpp
void NetStack::arp_input(const u8* p, u32 len) {
    if (len < 28) return;
    u16 op; memcpy(&op, p, 2);
    MacAddr sha; memcpy(sha.b, p + 2, 6);
    u32 sip; memcpy(&sip, p + 8, 4);
    MacAddr tha; memcpy(tha.b, p + 14, 6);
    u32 tip; memcpy(&tip, p + 20, 4);

    if (op == 1) {                       // request
        if (tip == ip || tip == 0xFFFFFFFF) {
            arp.add(sip, sha, k->ticks(), 1000);   // learn the requester
            ... build the 28-byte reply (op=2, our MAC, our IP) ...
            k->cable.transmit(nic, fr);
        }
    } else if (op == 2) {                // reply
        arp.add(tip, sha, k->ticks(), 1000);       // cache the answer
        flush_queued(tip);                                  // send what we held
    }
}
```

> **Design decision. *Queue the packets, don't block, when ARP is
> pending.* When `ip_output` needs to send to an IP whose MAC we don't
> have, it *cannot* block the calling task (the caller might be mid-syscall;
> blocking a whole task on a broadcast ARP is ugly and racy). Instead it
> broadcasts the ARP request **and *queues the packet* in `net.queued`**:
> ```cpp
> MacAddr* mac = arp_find(dst);
> if (!mac) {
>     arp_request(dst);
>     QueuedPkt q{dst, proto, pkt, k->ticks()};
>     queued.push_back(std::move(q));
>     return false;                      // "queued, not sent"
> }
> ```
> When the ARP *reply* arrives (`arp_input`, `op==2`), `flush_queued(tip)`
> sends every held packet for that IP. And `on_tick` *expires* queued
> packets after 100 ticks (if the host never answered, the ARP is dead and
> the held packets are dropped). This "queue + flush + expire" is the whole
> "L3 is async on top of L2" idea: a packet *waits* for an address, and the
> *address* is what releases it. (It is also why `ip_output` returns a
> `bool`: `true` = sent, `false` = queued.)

## L3-b: IPv4 — the packet

The IP header is 20 bytes (Appendix B has the full layout):

```cpp
struct IPhdr {                       // 20 bytes
    u8 ver_ihl;                      // 0x45 (v4, IHL=5)
    u8 tos;
    u16 len;                         // total length (incl. this header)
    u16 id;
    u16 frag;
    u8 ttl;
    u8 proto;                        // PROTO_ICMP=1, PROTO_TCP=6, PROTO_UDP=17
    u16 csum;
    u32 src, dst;                    // network order
};
static_assert(sizeof(IPhdr) == 20, "IP header must be 20 bytes");
```

**Input** (`ip_input`) — verify, then *dispatch by protocol*:

```cpp
void NetStack::ip_input(const u8* p, u32 len) {
    if (len < 20) return;
    IPhdr h; memcpy(&h, p, 20);
    if (h.ver_ihl != 0x45) return;
    u16 ck = h.csum; h.csum = 0;
    if (ip_hdr_cksum(&h, 20) != ck) { dropped++; return; }   // corrupt
    if (h.dst != ip) return;                                 // not for us
    const u8* l4 = p + 20;
    u32 l4len = h.len - 20;
    switch (h.proto) {
        case PROTO_ICMP: icmp_input(l4, l4len, h.src); break;
        case PROTO_UDP:  udp_input(l4, l4len); break;
        case PROTO_TCP:  tcp_input(l4, l4len, h.src); break;
        default: dropped++; break;
    }
}
```

- **Checksum** (recompute and compare) — a corrupt header is dropped.
- **`h.dst != ip`** — "not for us" (we are 192.168.1.1; a packet to
  192.168.1.2 is the remote host's, not ours).
- **Dispatch** on `proto` to the L4 handler (ICMP / UDP / TCP).

**Output** (`ip_output`) — build the header, checksum, *resolve the MAC*,
frame it:

```cpp
bool NetStack::ip_output(u32 dst, const u8* l4, u32 l4_len, u8 proto) {
    IPhdr h{};
    h.ver_ihl = 0x45; h.tos = 0;
    h.len = (u16)(20 + l4_len);
    h.id = ++id_seq;
    h.ttl = 64;
    h.proto = proto;
    h.src = ip;
    // loopback: the packet comes back through ip_input(), which only accepts
    // frames addressed to us, so rewrite the destination.
    h.dst = ((dst >> 24) == 127) ? ip : dst;
    h.csum = 0;
    h.csum = ip_hdr_cksum(&h, 20);

    std::vector<u8> pkt;
    pkt.insert(pkt.end(), (u8*)&h, (u8*)&h + 20);
    pkt.insert(pkt.end(), l4, l4 + l4_len);

    if (h.dst == ip) {                   // loopback
        ip_input(pkt.data(), (u32)pkt.size());
        return true;
    }
    MacAddr* mac = arp_find(dst);
    if (!mac) {
        arp_request(dst);
        QueuedPkt q; q.dst = dst; q.proto = proto; q.payload = pkt;
        q.enq_tick = k->ticks();
        queued.push_back(std::move(q));
        return false;
    }
    EtherFrame fr;
    fr.dst = *mac; fr.src = nic->mac;
    fr.payload.push_back(1);                      // IP tag
    fr.payload.insert(fr.payload.end(), pkt.begin(), pkt.end());
    nic->tx_frames++; nic->tx_bytes += (u64)fr.payload.size();
    k->cable.transmit(nic, fr);
    return true;
}
```

Walk the decisions, in order:

- **Loopback (127.x).** If the destination is `127.0.0.1` (or any 127.x),
  we're talking to *ourselves*. Two things happen: (a) the IP `dst` is
  *rewritten to our own IP* (because `ip_input` drops anything with
  `dst != ip`, and a 127.x dst would fail that check), and (b) the packet
  is *delivered synchronously* (`ip_input` called directly) instead of
  going out on the cable — a loopback doesn't cross the wire. (This is why
  `httpd` + `wget` to `127.0.0.1` work without a second machine: Chapter
  20.)
- **Normal path.** Look up the MAC. If unknown → ARP-request + queue (above).
  If known → wrap in a frame (tag `1` = IP) and `transmit`.

> **Pitfall we hit — the loopback `dst` rewrite.** The first `ip_output`
> did *not* rewrite `127.x` to `our ip`. So `wget http://127.0.0.1/`
> (Chapter 20) built a packet with `dst = 127.0.0.1`, *sent it on the
> cable* (it's not `h.dst == ip`, so the loopback short-circuit didn't
> fire), and the *remote host* received a frame with `dst=127.0.0.1`,
> dropped it in its `ip_input` (`h.dst != 192.168.1.2`), and nothing came
> back. The local `httpd`'s `accept`/`recv` then blocked *forever* (the
> client's SYN never got a SYN-ACK) and the test hung. The fix is the one
> line: `h.dst = ((dst >> 24) == 127) ? ip : dst;` — *treat 127.x as
> "us,"* so the loopback short-circuit fires and the pseudo-header
> checksum (which embeds `dst`) stays consistent. **Loopback is "talk to
> myself," and the only way to "talk to myself" through a stack that
> validates `dst == my ip` is to *lie about the destination* (rewrite it to
> my own IP) and skip the wire.** (The client's `sc_connect` does the same
> rewrite *before* building the 4-tuple, so the L4 matching is consistent
> too — see Chapter 20.)

## The `netstat` program (L1–L3 made visible)

You can *watch* the wire. `netstat` (programs.cpp) pulls the NIC's counters
and the stack's state into a `NetInfo` and prints them:

```cpp
snprintf(line, ..., "eth0 %s (%s)\n", me->k->ip_str(ni.ip).c_str(), ni.mac);
snprintf(line, ..., "  frames: tx %llu rx %llu | bytes: tx %llu rx %llu\n", ...);
snprintf(line, ..., "  tcp: tx %llu rx %llu retrans %llu dropped %llu\n", ...);
snprintf(line, ..., "  sockets %u conns %u arp entries %u\n", ...);
snprintf(line, ..., "  remote host: icmp %u udp-echo %u http %u\n", ...);
```

`tx_frames`/`rx_frames` are the *frame* counts on the NIC (L1). `retrans`
is the TCP retransmit count (Chapter 19). `arp entries` is the ARP table
size. The `remote host` line is the *peer's* counters (it reports back its
own `icmp_replies` / `udp_echoes` / `http_hits`). This is how a test
*asserts* "the wire did something" — e.g. "after a ping, `rx_frames` went
up and `retrans == 0`."

> **Run it.** Boot (you'll see the banner `[ 0.003] eth0 up: 192.168.1.1/24,
> remote host 192.168.1.2 on cable`), then:
>
> ```
> mini-os:/$ netstat
> eth0 192.168.1.1 (52:54:00:00:00:01)
>   frames: tx 0 rx 0 | bytes: tx 0 rx 0
>   tcp: tx 0 rx 0 retrans 0 dropped 0
>   sockets 0 conns 0 arp entries 0
>   remote host: icmp 0 udp-echo 0 http 0
> ```
>
> (Everything is zero before any traffic. After `ping` (Chapter 18) or
> `udpecho`, the `frames` line is nonzero and the `arp entries` line is
> 1. In Chapter 21's chaos exercise you will watch the `retrans` counter
> climb as lost segments are resent — and find the edge where "reliable"
> stops being true.)

> **Your move.**
> 1. A frame arrives at `nic0` with `dst = 52:54:00:00:00:02` (the remote
>    host's MAC), not broadcast and not our MAC. Does our `input_frame`
>    process it? Why or why not? (No. The address check
>    `f.dst.is_broadcast() || f.dst == nic->mac` fails — it's *not for
>    us*. That frame was *meant for the remote host*; if we saw it, it
>    would be a *promiscuous-mode* capture, which we don't implement. In
>    our sim the cable delivers a frame to *both* NICs' `input_frame`, and
>    each *filters* by its own MAC — that's the "two machines on one
>    wire" model.)
> 2. `inet_cksum` folds `while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16)`.
>    Why must the carry be *added back* (and possibly more than once)?
>    What goes wrong if you just `sum & 0xFFFF`? (The ones' complement sum
>    is only well-defined *modulo 2^16 - 1*: a carry out of bit 15 is a
>    value of `2^16`, which is `1` in 16-bit wraparound arithmetic — so you
>    add it back. A single `& 0xFFFF` would *discard* that carry, giving a
>    sum that is `1` too low, and the checksum would mismatch. It can
>    cascade (adding the carry makes a new carry), hence the `while`.)
> 3. Why does the ARP *table* have a TTL (1000 ticks) *and* `ip_output`'s
>    queued packets expire (100 ticks)? Aren't those redundant? (They
>    protect *different* things. The table TTL is "this IP→MAC mapping may
>    be stale" (a host moved, rebooted) — *long* horizon. The queued-packet
>    expiry is "if the ARP *request* got no answer within 100 ticks, the
>    host is *down* (or the cable is cut), so these held packets will never
>    be delivered — drop them." *Short* horizon. Without the queued expiry,
>    a packet to a dead host would sit in `queued` forever (a leak); without
>    the table TTL, a *moved* host would keep using the *old* MAC forever.)

Next: [Chapter 18 — Ping & UDP](ch18-ping-and-udp.html).
