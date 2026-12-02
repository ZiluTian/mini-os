// net.cpp - our side of the network stack: NIC/cable, ARP, IPv4, ICMP, UDP,
// TCP, and the socket layer.
#include "kernel.h"
#include <cstring>
#include <cstdlib>
#include <iterator>
#include <algorithm>

// ---------------------------------------------------------------------------
// MacAddr
// ---------------------------------------------------------------------------
std::string MacAddr::str() const {
    char buf[18];
    snprintf(buf, sizeof buf, "%02x:%02x:%02x:%02x:%02x:%02x",
             b[0], b[1], b[2], b[3], b[4], b[5]);
    return buf;
}

MacAddr MacAddr::parse(const char* s) {
    MacAddr m;
    sscanf(s, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &m.b[0], &m.b[1], &m.b[2],
           &m.b[3], &m.b[4], &m.b[5]);
    return m;
}

// ---------------------------------------------------------------------------
// checksums
// ---------------------------------------------------------------------------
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

u16 l4_cksum(u8 proto, u32 src, u32 dst, u32 total_len, const u8* hdr, u32 hdr_len) {
    u32 sum = inet_cksum(hdr, hdr_len,
                         ((src >> 8) & 0xFFFF) + (src & 0xFFFF) +
                         ((dst >> 8) & 0xFFFF) + (dst & 0xFFFF) + total_len + proto);
    return sum ? (u16)~sum : 0xFFFF;
}

u32 tcp_rand(u32 seed) {
    // xorshift-ish
    u32 x = seed * 2654435761u + 1013904223u;
    x ^= x >> 13; x *= 0x5bd1e995u; x ^= x >> 15;
    return 0x10000000u + (x % 0x30000000u);
}

// ---------------------------------------------------------------------------
// VirtualCable
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// ARP
// ---------------------------------------------------------------------------
MacAddr* ArpTable::find(u32 ip, u64 now) {
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i].ip == ip) {
            if (t[i].expires_tick && now > t[i].expires_tick) { t.erase(t.begin() + i); return nullptr; }
            return &t[i].mac;
        }
    }
    return nullptr;
}

void ArpTable::add(u32 ip, const MacAddr& mac, u64 now, u64 ttl) {
    MacAddr* e = find(ip, now);
    if (e) { *e = mac; return; }
    t.push_back(Ent{ip, mac, now + ttl});
}

// ---------------------------------------------------------------------------
// NetStack: input path
// ---------------------------------------------------------------------------
void NetStack::input_frame(const EtherFrame& f) {
    if (f.payload.empty()) return;
    u8 tag = f.payload[0];
    if (f.dst.is_broadcast() || f.dst == nic->mac) {
        if (tag == 0)      arp_input(f.payload.data() + 1, (u32)f.payload.size() - 1);
        else if (tag == 1) ip_input(f.payload.data() + 1, (u32)f.payload.size() - 1);
    }
}

void NetStack::arp_input(const u8* p, u32 len) {
    if (len < 28) return;
    u16 op; memcpy(&op, p, 2);
    MacAddr sha; memcpy(sha.b, p + 2, 6);
    u32 sip; memcpy(&sip, p + 8, 4);
    MacAddr tha; memcpy(tha.b, p + 14, 6);
    u32 tip; memcpy(&tip, p + 20, 4);

    if (op == 1) {                       // request
        if (tip == ip || tip == 0xFFFFFFFF) {
            // learn the requester, reply
            arp.add(sip, sha, k->ticks(), 1000);
            u8 r[28];
            u16 rop = 2;
            memcpy(r, &rop, 2);
            memcpy(r + 2, nic->mac.b, 6);
            memcpy(r + 8, &ip, 4);
            memcpy(r + 14, tha.b, 6);
            memcpy(r + 20, &sip, 4);
            EtherFrame fr;
            fr.dst = sha; fr.src = nic->mac;
            fr.payload.push_back(0);
            fr.payload.insert(fr.payload.end(), r, r + 28);
            k->cable.transmit(nic, fr);
        }
    } else if (op == 2) {                // reply
        arp.add(tip, sha, k->ticks(), 1000);
        flush_queued(tip);
    }
}

void NetStack::ip_input(const u8* p, u32 len) {
    if (len < 20) return;
    IPhdr h;
    memcpy(&h, p, 20);
    if (h.ver_ihl != 0x45) return;
    u16 ck = h.csum; h.csum = 0;
    if (ip_hdr_cksum(&h, 20) != ck) { dropped++; return; }
    if (h.dst != ip) return;
    const u8* l4 = p + 20;
    u32 l4len = h.len - 20;
    switch (h.proto) {
        case PROTO_ICMP: icmp_input(l4, l4len, h.src); break;
        case PROTO_UDP:  udp_input(l4, l4len); break;
        case PROTO_TCP:  tcp_input(l4, l4len, h.src); break;
        default: dropped++; break;
    }
}

void NetStack::icmp_input(const u8* p, u32 len, u32 src_ip) {
    if (len < 12) return;
    IcmpHdr h;
    memcpy(&h, p, 12);
    u16 ck = h.csum; h.csum = 0;
    if (l4_cksum(PROTO_ICMP, ip, src_ip, len, (u8*)&h, 12) != ck) { dropped++; return; }
    if (h.type == 8) {                   // echo request -> reply
        IcmpHdr r = h;
        r.type = 0;
        r.csum = 0;
        r.csum = l4_cksum(PROTO_ICMP, ip, src_ip, len, (u8*)&r, 12);
        ip_output(src_ip, (const u8*)&r, len, PROTO_ICMP);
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
}

void NetStack::udp_input(const u8* p, u32 len) {
    if (len < 8) return;
    UdpHdr h;
    memcpy(&h, p, 8);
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

// ---------------------------------------------------------------------------
// NetStack: TCP
// ---------------------------------------------------------------------------
TcpConn* NetStack::find_conn(u32 dip, u16 dport, u32 sip, u16 sport) {
    for (auto* c : conns)
        if (!c->is_listener && c->state != 7 &&
            c->lip == dip && c->lport == dport && c->rip == sip && c->rport == sport)
            return c;
    return nullptr;
}

TcpConn* NetStack::find_listener(u16 lport) {
    for (auto* c : conns)
        if (c->is_listener && c->state == 1 && c->lport == lport) return c;
    return nullptr;
}

void NetStack::tcp_input(const u8* p, u32 len, u32 src_ip) {
    if (len < 16) return;
    TcpHdr h;
    memcpy(&h, p, 16);
    u16 ck = h.csum; h.csum = 0;
    if (l4_cksum(PROTO_TCP, ip, src_ip, len - 16, (u8*)&h, 16) != ck) { dropped++; return; }
    seg_rx++;

    const u8* data = p + 16;
    u32 dlen = len - 16;
    u8 fl = h.flags;

    TcpConn* c = find_conn(ip, h.dp, src_ip, h.sp);
    if (!c) {
        TcpConn* L = find_listener(h.dp);
        if (L && (fl & TH_SYN)) {
            // new connection: SYN -> SYN-ACK
            c = new TcpConn();
            c->k = k; c->net = this;
            c->lip = ip; c->lport = h.dp; c->rip = src_ip; c->rport = h.sp;
            c->state = 3;
            c->listener = L;
            c->iss = tcp_rand((u32)k->ticks() ^ h.sp);
            c->snd_nxt = c->iss;
            c->rcv_nxt = h.seq + 1;
            c->created_tick = k->ticks();
            conns.push_back(c);
            tcp_segment(c, nullptr, 0, true, false, true);   // SYN-ACK
            return;
        }
        // unsolicited: RST
        TcpHdr r{};
        r.sp = h.dp; r.dp = h.sp;
        r.seq = 0; r.ack = h.seq + 1;
        r.off = 0; r.flags = TH_RST;
        r.csum = 0;
        r.csum = l4_cksum(PROTO_TCP, ip, src_ip, 0, (u8*)&r, 16);
        ip_output(src_ip, (const u8*)&r, 16, PROTO_TCP);
        return;
    }

    if (fl & TH_RST) {
        if (c->sock) {
            Socket* s = c->sock;
            if (s->wait_ct) { s->wait_ct->pending = SResult{-(s64)E_CONNREFUSED, nullptr}; k->wake_task(s->wait_ct); s->wait_ct = nullptr; }
            if (s->wait_rd) { s->wait_rd->pending = SResult{-(s64)E_CONNREFUSED, nullptr}; k->wake_task(s->wait_rd); s->wait_rd = nullptr; }
        }
        free_conn(c);
        return;
    }

    // ack bookkeeping (covers retransmits we sent)
    if (fl & TH_ACK) {
        if (h.ack > c->snd_una) c->snd_una = h.ack;
        if (c->retx_n > 0 && h.ack > c->retx_seq) c->retx_n = 0;
    }

    switch (c->state) {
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
        case 3: {  // SYN_RCVD: expect ACK
            if (fl & TH_ACK && h.ack == c->iss + 1) {
                c->state = 4;
                if (dlen && h.seq == c->rcv_nxt && c->sock) {
                    c->sock->rx.insert(c->sock->rx.end(), data, data + dlen);
                    c->rcv_nxt += dlen;
                }
                socket_established(c);
            }
            return;
        }
        default:   // ESTAB / FIN_RCVD / CLOSING
            break;
    }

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

    if (c->state == 7) free_conn(c);
}

// ---------------------------------------------------------------------------
// NetStack: output
// ---------------------------------------------------------------------------
u32 NetStack::new_ephemeral() {
    u32 p = ++ephemeral;
    if (p >= 0x7FFF) p = 1024;
    return (u16)p;
}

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
        QueuedPkt q;
        q.dst = dst; q.proto = proto; q.payload = pkt;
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

void NetStack::flush_queued(u32 dst) {
    for (auto it = queued.begin(); it != queued.end();) {
        MacAddr* m = arp_find(dst);
        if (it->dst == dst && m) {
            EtherFrame fr;
            fr.dst = *m; fr.src = nic->mac;
            fr.payload.push_back(1);
            fr.payload.insert(fr.payload.end(), it->payload.begin(), it->payload.end());
            nic->tx_frames++; nic->tx_bytes += (u64)fr.payload.size();
            k->cable.transmit(nic, fr);
            it = queued.erase(it);
        } else ++it;
    }
}

void NetStack::arp_request(u32 ipaddr) {
    u8 req[28];
    u16 op = 1;
    memcpy(req, &op, 2);
    memcpy(req + 2, nic->mac.b, 6);
    memcpy(req + 8, &ipaddr, 4);
    memset(req + 14, 0, 6);
    memcpy(req + 20, &ipaddr, 4);
    MacAddr bc{};
    memset(bc.b, 0xFF, 6);
    EtherFrame fr;
    fr.dst = bc; fr.src = nic->mac;
    fr.payload.push_back(0);                      // ARP tag
    fr.payload.insert(fr.payload.end(), req, req + 28);
    k->cable.transmit(nic, fr);
}

MacAddr* NetStack::arp_find(u32 ipaddr) { return arp.find(ipaddr, k->ticks()); }

void NetStack::tcp_segment(TcpConn* c, const u8* data, u32 len, bool syn, bool fin, bool ack) {
    TcpHdr h{};
    h.sp = c->lport; h.dp = c->rport;
    h.seq = c->snd_nxt;
    h.ack = c->rcv_nxt;
    h.off = 0;
    h.flags = (syn ? TH_SYN : 0) | (fin ? TH_FIN : 0) | (ack ? TH_ACK : 0);
    h.csum = 0;

    u32 total = 16 + len;
    std::vector<u8> pkt(total);
    memcpy(pkt.data(), &h, 16);
    if (len) memcpy(pkt.data() + 16, data, len);
    h.csum = l4_cksum(PROTO_TCP, c->lip, c->rip, len, pkt.data(), 16);
    memcpy(pkt.data() + 14, &h.csum, 2);

    if (syn) c->snd_nxt++;
    c->snd_nxt += len;
    if (fin) c->snd_nxt++;

    ip_output(c->rip, pkt.data(), (u32)pkt.size(), PROTO_TCP);
    seg_tx++;
    if (len || fin) {
        c->retx = pkt;
        c->retx_seq = h.seq;
        c->retx_fin = fin;
        c->retx_deadline = k->ticks() + 5;        // RTO = 50 ms
        c->retx_n = 1;
    }
}

// ---------------------------------------------------------------------------
// NetStack: housekeeping
// ---------------------------------------------------------------------------
void NetStack::on_tick() {
    // ping timeouts
    for (auto it = pings.begin(); it != pings.end();) {
        if (k->ticks() - it->t0 > 200) {
            it->t->pending = SResult{-(s64)E_TIMEDOUT, nullptr};
            k->wake_task(it->t);
            it = pings.erase(it);
        } else ++it;
    }
    // queued-packet expiry (ARP never answered)
    for (auto it = queued.begin(); it != queued.end();) {
        if (k->ticks() - it->enq_tick > 100) it = queued.erase(it);
        else ++it;
    }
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
    // half-open CLOSING conns that never see the peer FIN
    for (auto* c : conns) {
        if (c->state == 6 && k->ticks() - c->created_tick > 1000) free_conn(c);
    }
}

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

// A task that dies while a ping is in flight would leave a dangling Task*
// in the ping table (woken by the reply or the 2 s timeout).
void NetStack::drop_task(Task* t) {
    for (auto it = pings.begin(); it != pings.end();)
        it = (it->t == t) ? pings.erase(it) : std::next(it);
}

// ---------------------------------------------------------------------------
// sockets / conns management
// ---------------------------------------------------------------------------
Socket* NetStack::find_udp(u16 port) {
    for (auto* s : socks)
        if (s->type == SOCK_DGRAM && s->lport == port) return s;
    return nullptr;
}

void NetStack::free_socket(Socket* s) {
    for (auto it = socks.begin(); it != socks.end(); ++it)
        if (*it == s) { socks.erase(it); break; }
    for (auto* c : conns) if (c->sock == s) c->sock = nullptr;  // no dangles
    if (s->conn && !s->conn->is_listener) {
        // drop our side
        if (s->conn->state == 4 || s->conn->state == 5) {
            tcp_segment(s->conn, nullptr, 0, false, true, false);  // FIN
            s->conn->state = 6;
        }
    }
    delete s;
}

void NetStack::close_socket(Socket* s) {
    if (s->closed) return;
    s->closed = true;
    // unblock anyone waiting on this socket
    if (s->wait_acc) { s->wait_acc->pending = SResult{-(s64)E_NOTCONN, nullptr}; k->wake_task(s->wait_acc); s->wait_acc = nullptr; }
    if (s->wait_ct) { s->wait_ct->pending = SResult{-(s64)E_NOTCONN, nullptr}; k->wake_task(s->wait_ct); s->wait_ct = nullptr; }
    if (s->type == SOCK_STREAM) {
        if (s->conn) {
            if (s->conn->state == 4 || s->conn->state == 5) {
                tcp_segment(s->conn, nullptr, 0, false, true, false);  // FIN
                s->conn->state = 6;
            }
        } else {
            // listener: tear it down with its pending conns
            for (auto* c : s->pending) free_conn(c);
            s->pending.clear();
            for (auto* L : conns)
                if (L->is_listener && L->sock == s) L->state = 7;
            for (auto it = conns.begin(); it != conns.end();)
                it = ((*it)->state == 7) ? conns.erase(it) : ++it;
        }
    }
    free_socket(s);
}

void NetStack::free_conn(TcpConn* c) {
    for (auto it = conns.begin(); it != conns.end(); ++it)
        if (*it == c) { conns.erase(it); break; }
    if (c->sock) {
        c->sock->conn = nullptr;
        c->sock->eof = true;
        if (c->sock->wait_rd && c->sock->wait_rd->state == TASK_BLOCKED) {
            c->sock->wait_rd->pending = SResult{-(s64)E_NOTCONN, nullptr};
            k->wake_task(c->sock->wait_rd);
        }
        if (c->sock->wait_ct && c->sock->wait_ct->state == TASK_BLOCKED) {
            c->sock->wait_ct->pending = SResult{-(s64)E_NOTCONN, nullptr};
            k->wake_task(c->sock->wait_ct);
        }
        c->sock->wait_rd = nullptr;
        c->sock->wait_ct = nullptr;
    }
    delete c;
}

void NetStack::socket_eof(TcpConn* c) {
    if (!c->sock) return;
    c->sock->eof = true;
    if (c->sock->wait_rd && c->sock->wait_rd->state == TASK_BLOCKED) {
        c->sock->wait_rd->pending = SResult{0, nullptr};   // recv() -> 0 (EOF)
        k->wake_task(c->sock->wait_rd);
    }
    c->sock->wait_rd = nullptr;
}

void NetStack::socket_established(TcpConn* c) {
    if (!c->listener || !c->listener->sock) return;
    Socket* L = c->listener->sock;
    Socket* cs = new Socket();
    cs->k = k;
    cs->owner = L->owner;
    cs->type = SOCK_STREAM;
    cs->lport = c->lport;
    cs->laddr = ip;
    cs->raddr = c->rip;
    cs->rport = c->rport;
    cs->conn = c;
    c->sock = cs;
    socks.push_back(cs);
    if (L->owner) {
        int fd = k->alloc_fd(L->owner);
        if (fd >= 0) {
            u8* p = k->kheap.alloc(sizeof(File));
            if (p) {
                File* f = (File*)p;
                f->vops = &SOCK_VOPS;
                f->fs = nullptr;
                f->dev = (void*)cs;
                f->ino = nullptr;
                f->off = 0;
                f->flags = O_RDWR;
                f->refcnt = 1;
                f->extra = 0;
                L->owner->fd[fd] = f;
                c->accept_fd = fd;
            }
        }
    }
    L->pending.push_back(c);
    if (L->wait_acc && L->wait_acc->state == TASK_BLOCKED) {
        L->wait_acc->pending = SResult{(s64)c->accept_fd, nullptr};
        k->wake_task(L->wait_acc);
        L->wait_acc = nullptr;
    }
}
