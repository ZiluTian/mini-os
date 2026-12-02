# Appendix B — Wire formats

Everything that ever travels on the virtual cable is an `EtherFrame`
(net.h) with a **one-byte tag** at the front of the payload — the stand-in
for Ethernet's EtherType field:

```
[ dst MAC (6) | src MAC (6) | tag (1) | L3 packet ... ]
                                              tag 0 = ARP, 1 = IP
```

The cable itself has two physical properties and no others: a frame
transmitted at tick *n* is delivered at tick *n+1* (the `flush`, Chapter
17), and if `chaos` is armed, each frame is dropped whole with probability
`chaos_pct` (default 20%, driven by the unseeded `rand()` — Chapter 21's
chaos exercise). No bit errors, no reordering, no jitter: that absence is
part of the design (Chapter 23's ledger).

There are exactly two NICs on this cable:

| NIC | MAC | IP | who |
| --- | --- | --- | --- |
| `nic0` | `52:54:00:00:00:01` | 192.168.1.1 | this OS |
| `nic1` | `52:54:00:00:00:02` | 192.168.1.2 | the remote host |

One honest note about byte order: the headers below are *packed little-endian
host values*, not RFC big-endian. That is fine — this cable has exactly two
endpoints and both agree, which is all a link needs. A real wire would
reverse every multi-byte field.

## L3: IPv4 (20 bytes)

`IPhdr`, ver_ihl pinned to `0x45` (version 4, 5-word header, no options):

| offset | size | field | value / note |
| --- | --- | --- | --- |
| 0 | 1 | `ver_ihl` | always `0x45` |
| 1 | 1 | `tos` | `0` |
| 2 | 2 | `len` | *total* length including this header |
| 4 | 2 | `id` | from `id_seq` (starts at 1000, per stack) |
| 6 | 2 | `frag` | `0` — no fragmentation |
| 8 | 1 | `ttl` | `64` |
| 9 | 1 | `proto` | `1` ICMP, `6` TCP, `17` UDP |
| 10 | 2 | `csum` | over the 20-byte header (field zeroed first) |
| 12 | 4 | `src` | source IP |
| 16 | 4 | `dst` | destination IP |

Input discipline (net.cpp `ip_input`): `ver_ihl != 0x45` → drop; header
checksum fails → drop (and count it in `dropped`); `dst != our ip` →
ignore. Loopback is the special case: a packet whose destination is
`127.x` is *rewritten to our own IP and fed straight into `ip_input`* —
never onto the cable (Chapter 17).

## L2.5: ARP (28 bytes)

| offset | size | field |
| --- | --- | --- |
| 0 | 2 | `op` — `1` request, `2` reply |
| 2 | 6 | sender MAC |
| 8 | 4 | sender IP |
| 12 | 2 | (padding) |
| 14 | 6 | target MAC (zero in a request) |
| 20 | 4 | target IP |
| 24 | 4 | (padding) |

- **Request** is broadcast (`dst = FF:FF:FF:FF:FF:FF`), asking "who has
  `<target IP>`?" A stack that is asked (or hears a broadcast) *learns the
  sender* (entry, TTL **1000 ticks**) and replies unicast.
- **Reply** teaches the asker the target's MAC and triggers
  `flush_queued`: every IP packet that was waiting on this address goes
  out. Packets waiting on an unanswered ARP *expire after 100 ticks*
  (the `queued` table) — that is the silent "network unreachable" of this
  OS.
- The `arp` table is plain `(ip → mac, expires_tick)`; `find` is the only
  consumer, and `netstat` counts its entries (Chapter 17's boundary test
  probes the `ttl` comparison directly).

## L4: ICMP echo (12 bytes)

`IcmpHdr` — this OS speaks only echo request/reply:

| offset | size | field |
| --- | --- | --- |
| 0 | 1 | `type` — `8` request, `0` reply |
| 1 | 1 | `code` — `0` |
| 2 | 2 | `csum` — L4 checksum over the 12 bytes |
| 4 | 2 | `id` — the pinger's `pid & 0xFFFF` |
| 6 | 2 | `seq` — the tick count at send time |
| 8 | 4 | `data` — always `0x4D4E494F` (the letters M-N-I-O, big-endian) |

A request to us is *reflected* (type flipped, checksum recomputed, sent
back to the requester). A reply is matched on `id` (our pings are keyed
by pid, so a pinger has at most one flight at a time — and `drop_task`
scrubs the table if the pinger dies mid-flight, Chapter 18's pitfall).
RTT is `(ticks - t0) × 10` ms; a flight older than **200 ticks** wakes
the pinger with `-E_TIMEDOUT`.

## L4: UDP (8-byte header + datagram)

| offset | size | field |
| --- | --- | --- |
| 0 | 2 | `sp` source port |
| 2 | 2 | `dp` destination port |
| 4 | 2 | `len` — the *whole datagram*, header included |
| 6 | 2 | `csum` — over the whole datagram, with pseudo-header |

Two behaviors worth naming:

- **The checksum's pseudo-header** (Chapter 17's math):
  `l4_cksum(proto, src_ip, dst_ip, total_len, ...)`, where for UDP
  `total_len` is the *full datagram* length. That is why a corrupted *IP*
  header invalidates the L4 checksum — and why the test suite's
  pseudo-header case (Chapter 21) exists.
- **No delivery, no errors.** A datagram for a port with no bound socket
  is simply dropped (counted, never reported) — no ICMP
  port-unreachable, no connection to break (Chapter 23's ledger).

## L4: TCP (16-byte header — the shrunken one)

`TcpHdr` is a 16-byte TCP header: *no window field, no options*
(Chapter 19's named simplification — this is why a mini-os segment is
**not** wire-compatible with a real one, even though the state machine
is the real one):

| offset | size | field |
| --- | --- | --- |
| 0 | 2 | `sp` source port |
| 2 | 2 | `dp` destination port |
| 4 | 4 | `seq` |
| 8 | 4 | `ack` |
| 12 | 1 | `off` — dataoff << 4; always `0` |
| 13 | 1 | `flags` — `FIN=1, SYN=2, RST=4, PSH=8, ACK=0x10` |
| 14 | 2 | `csum` — L4 checksum, pseudo-header as TCP requires (`total_len` = the *data* length, header excluded) |

**Sequence arithmetic** (the whole of `tcp_segment`): the segment goes out
with `seq = snd_nxt`; then `snd_nxt += (syn ? 1 : 0) + len + (fin ? 1 :
0)` — SYN and FIN *each consume a sequence number*. The receiver's
`rcv_nxt` advances by the same rule as in-order data arrives.

**The retransmit timer** (Chapter 17's pitfall lives here): a segment is
armed for retransmission only `if (len || fin)` — data and FIN. When the
deadline (now + **5 ticks**, the RTO) passes without an ACK for it, the
stored copy is resent: the checksum field (offset 14) is *zeroed first*,
the sum recomputed, `seq` restored from `retx_seq`, `ack` set to the
*current* `rcv_nxt`. After **6 retransmissions** the connection gives up:
blocked `connect`/`recv` waiters wake with `-E_TIMEDOUT` and the
connection is freed. (The `if (len || fin)` test is also the seam Chapter
21's chaos exercise found — a lost SYN has no timer at all.)

**The state machine** (Chapter 19), client side:

```
0 ——— SYN ———▶ 2 SYN_SENT ——— SYN-ACK ———▶ 4 ESTABLISHED
                  ▲                        │  ▲
                  │                        ▼  │
              (no: see the seam)         6 CLOSING
                                        (FIN, both ways)
7 = DONE: the conn is freed from the vector
```

`1 LISTEN` is the listener's state; `3 SYN_RCVD` is a spawned, not-yet
finished connection — on the server side, one that has answered a SYN
but is not yet *bound* to a user socket (`accept` does that); on the
client side, one that has received its SYN-ACK and is waiting out the
handshake. `5 FIN_RCVD` the peer-closed half. A `CLOSING` conn that
never sees the peer's FIN is freed after **1000 ticks**.

**The remote host's TCP** (net_remote.cpp) is the deliberately poor
server — the one that makes our client's reliability earn its keep:

| behavior | detail |
| --- | --- |
| states it uses | `1` (after our SYN), `6`, `7` — it never `ESTAB`-s; it just serves in-order data |
| SYN | answers with one SYN-ACK; a *repeated* SYN gets a bare re-ACK, and the SYN-ACK itself is **never retransmitted** |
| data | served *once*: `responded` guards the reply; a lost body is never resent (the client's timer was cancelled by the ACK of its own data) |
| FIN | answers ACK+FIN, then deletes the conn 5 ticks later |
| OOO / duplicate | bare re-ACK (the NACK-by-re-ACK, Chapter 19) |

**Port map on the remote host**: UDP `7` = discard/echo, TCP `9` =
one-shot echo, TCP `80` = its HTTP page ("hello from the REMOTE HOST").
Remote RTT over this cable is **2 ticks** (20 ms), because the peer
answers synchronously inside the same frame's delivery.

**Numbers that belong to this stack** (for tests and exercises):

| constant | value | where |
| --- | --- | --- |
| RTO | 5 ticks | `tcp_segment`, `on_tick` |
| retransmit give-up | `retx_n > 6` (≈ 300 ms) | `on_tick` |
| CLOSING cleanup | 1000 ticks | `on_tick` |
| ping timeout | 200 ticks | `on_tick` |
| ARP entry TTL | 1000 ticks | `arp_input` |
| queued-pkt expiry | 100 ticks | `on_tick` |
| remote close-delay | 5 ticks | `RemoteHost::on_tick` |
| ephemeral ports | from 1024, wrap at `0x7FFF` | `new_ephemeral` |
| ISS range | `0x10000000`…`0x40000000` | `tcp_rand` |
| cable latency | 1 tick | `VirtualCable` |
| chaos | off by default; `chaos_pct = 20` | `VirtualCable` |

---

Next: [Appendix C — The disk format](appendix-c-disk-format.html).
