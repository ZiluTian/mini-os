// net_remote.cpp - RemoteHost: a second machine on the virtual cable.
// It runs its own minimal protocol stack:
//   - answers ARP requests for 192.168.1.2
//   - replies to ICMP echo requests (ping)
//   - echoes UDP datagrams sent to port 7 (the classic "discard" port)
//   - serves a static HTTP page on TCP port 80
//   - TCP echo on port 9
// It learns our MAC address from every frame it receives (including the
// broadcast ARP requests we send while resolving its address).
#include "kernel.h"
#include <cstring>

// ---------------------------------------------------------------------------
// L2 input
// ---------------------------------------------------------------------------
void RemoteHost::input_frame(const EtherFrame& f) {
    rx_frames++;
    if (f.payload.empty()) return;
    if (f.dst.is_broadcast() || f.dst == nic->mac) {
        peer_mac = f.src;                       // learn our neighbor's MAC
        u8 tag = f.payload[0];
        if (tag == 0) {                         // ARP
            const u8* p = f.payload.data() + 1;
            u32 len = (u32)f.payload.size() - 1;
            if (len < 28) return;
            u16 op; memcpy(&op, p, 2);
            MacAddr sha; memcpy(sha.b, p + 2, 6);
            u32 tip; memcpy(&tip, p + 20, 4);
            if (op == 1 && tip == ip) {         // request for us -> reply
                u8 r[28];
                u16 rop = 2;
                memcpy(r, &rop, 2);
                memcpy(r + 2, nic->mac.b, 6);
                memcpy(r + 8, &ip, 4);
                memcpy(r + 14, sha.b, 6);
                memcpy(r + 20, &tip, 4);
                EtherFrame fr;
                fr.dst = sha; fr.src = nic->mac;
                fr.payload.push_back(0);
                fr.payload.insert(fr.payload.end(), r, r + 28);
                tx_frames++;
                k->cable.transmit(nic, fr);
            }
        } else if (tag == 1) {                  // IPv4
            const u8* p = f.payload.data() + 1;
            ip_input(p, (u32)f.payload.size() - 1, 0);
        }
    }
}

// ---------------------------------------------------------------------------
// L3 input
// ---------------------------------------------------------------------------
void RemoteHost::ip_input(const u8* p, u32 len, u32 src) {
    if (len < 20) return;
    IPhdr h;
    memcpy(&h, p, 20);
    if (h.ver_ihl != 0x45) return;
    u16 ck = h.csum; h.csum = 0;
    if (ip_hdr_cksum(&h, 20) != ck) return;
    if (h.dst != ip) return;
    src = h.src;
    const u8* l4 = p + 20;
    u32 l4len = h.len - 20;
    switch (h.proto) {
        case PROTO_ICMP: {
            if (l4len < 12) return;
            IcmpHdr ih;
            memcpy(&ih, l4, 12);
            u16 ck2 = ih.csum; ih.csum = 0;
            if (l4_cksum(PROTO_ICMP, ip, src, l4len, (u8*)&ih, 12) != ck2) return;
            if (ih.type == 8) {                // echo request -> reply
                IcmpHdr r = ih;
                r.type = 0;
                r.csum = 0;
                r.csum = l4_cksum(PROTO_ICMP, ip, src, l4len, (u8*)&r, 12);
                icmp_replies++;
                tx(src, (const u8*)&r, l4len, PROTO_ICMP);
            }
            break;
        }
        case PROTO_UDP: {
            if (l4len < 8) return;
            UdpHdr uh;
            memcpy(&uh, l4, 8);
            u16 dlen = uh.len;
            if (dlen < 8 || dlen > l4len) return;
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
        case PROTO_TCP:
            tcp_input(l4, l4len, src);
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// L4 TCP (server side; no retransmission needed - the client retransmits)
// ---------------------------------------------------------------------------
void RemoteHost::tcp_input(const u8* p, u32 len, u32 src) {
    if (len < 16) return;
    TcpHdr h;
    memcpy(&h, p, 16);
    u16 ck = h.csum; h.csum = 0;
    if (l4_cksum(PROTO_TCP, ip, src, len - 16, (u8*)&h, 16) != ck) return;
    const u8* data = p + 16;
    u32 dlen = len - 16;

    RConn* c = nullptr;
    for (auto* x : conns)
        if (x->state != 7 && x->lport == h.dp && x->rip == src && x->rport == h.sp)
            c = x;
    if (!c) {
        if (h.flags & TH_SYN) {               // new connection: SYN-ACK
            c = new RConn();
            c->lport = h.dp; c->rip = src; c->rport = h.sp;
            c->state = 1;                      // SYN_RCVD
            c->iss = tcp_rand((u32)k->ticks() ^ h.sp);
            c->snd_nxt = c->iss;
            c->rcv_nxt = h.seq + 1;
            c->created_tick = k->ticks();
            conns.push_back(c);
            tcp_send(c, nullptr, 0, true, false);
            return;
        }
        // unsolicited: RST
        TcpHdr r{};
        r.sp = h.dp; r.dp = h.sp;
        r.ack = h.seq + 1;
        r.flags = TH_RST;
        r.csum = 0;
        r.csum = l4_cksum(PROTO_TCP, ip, src, 0, (u8*)&r, 16);
        tx(src, (const u8*)&r, 16, PROTO_TCP);
        return;
    }

    if (h.flags & TH_RST) {                    // peer aborted
        c->state = 7;
        return;
    }
    bool fin = h.flags & TH_FIN;

    if (h.seq == c->rcv_nxt) {
        if (dlen) c->rx.insert(c->rx.end(), data, data + dlen);
        c->rcv_nxt += dlen + (fin ? 1 : 0);

        // in-order data: serve it
        if (dlen && !c->responded) {
            if (c->lport == 80) http_serve(c);
            else if (c->lport == 9) {          // echo service
                c->responded = true;
                tcp_send(c, c->rx.data(), (u32)c->rx.size(), false, false);
                c->rx.clear();
            }
        }
        if (fin) {                             // peer FIN: ACK + FIN
            c->fin_rx = true;
            tcp_send(c, nullptr, 0, false, true);
            c->state = 6;                      // CLOSING
            c->close_tick = k->ticks();
        } else {
            tcp_send(c, nullptr, 0, false, false);   // plain ACK
        }
    } else if (h.seq < c->rcv_nxt) {
        tcp_send(c, nullptr, 0, false, false);      // duplicate: pure ACK
    } else {
        // out of order: NACK by acking current position (client retransmits)
        tcp_send(c, nullptr, 0, false, false);
    }
}

void RemoteHost::tcp_send(RConn* c, const u8* data, u32 len, bool syn, bool fin) {
    TcpHdr h{};
    h.sp = c->lport; h.dp = c->rport;
    h.seq = c->snd_nxt;
    h.ack = c->rcv_nxt;
    h.flags = (syn ? TH_SYN : 0) | (fin ? TH_FIN : 0) | TH_ACK;
    h.csum = 0;
    u32 total = 16 + len;
    std::vector<u8> pkt(total);
    memcpy(pkt.data(), &h, 16);
    if (len) memcpy(pkt.data() + 16, data, len);
    h.csum = l4_cksum(PROTO_TCP, ip, c->rip, len, pkt.data(), 16);
    memcpy(pkt.data() + 14, &h.csum, 2);
    if (syn) c->snd_nxt++;
    c->snd_nxt += len;
    if (fin) c->snd_nxt++;
    tx(c->rip, pkt.data(), (u32)pkt.size(), PROTO_TCP);
}

void RemoteHost::http_serve(RConn* c) {
    http_hits++;
    c->responded = true;
    std::string req((const char*)c->rx.data(), c->rx.size());
    std::string path = "/";
    size_t a = req.find(' '), b = req.rfind(' ');
    if (a != std::string::npos && b > a) path = req.substr(a + 1, b - a - 1);
    u32 blen = 0;
    const u8* body = http_body(path, blen);
    std::vector<u8> out;
    char hdr[128];
    int hl = snprintf(hdr, sizeof hdr,
                      "HTTP/1.0 200 OK\r\n"
                      "Content-Type: text/html\r\n"
                      "Content-Length: %u\r\n"
                      "Connection: close\r\n\r\n", blen);
    out.insert(out.end(), hdr, hdr + hl);
    out.insert(out.end(), body, body + blen);
    tcp_send(c, out.data(), (u32)out.size(), false, false);
    tcp_send(c, nullptr, 0, false, true);      // then FIN
    c->state = 6;
    c->close_tick = k->ticks();
}

const u8* RemoteHost::http_body(const std::string& path, u32& out_len) {
    static const char* page =
        "<html><body style='background:#1e0c1e;color:#ff7fd4;font:14px monospace'>"
        "<pre>\n"
        "  +-------------------------------------+\n"
        "  |  hello from the REMOTE HOST         |\n"
        "  |  192.168.1.2, the other end of the  |\n"
        "  |  virtual ethernet cable             |\n"
        "  +-------------------------------------+\n"
        "  this page was served by its own       \n"
        "  mini TCP stack (port 80).\n\n</pre></body></html>\n";
    (void)path;
    out_len = (u32)strlen(page);
    return (const u8*)page;
}

// ---------------------------------------------------------------------------
// housekeeping
// ---------------------------------------------------------------------------
void RemoteHost::on_tick() {
    for (auto it = conns.begin(); it != conns.end();) {
        RConn* c = *it;
        if (c->state == 7) { delete c; it = conns.erase(it); continue; }
        if (c->state == 6 && k->ticks() - c->close_tick > 5) c->state = 7;
        ++it;
    }
}

// ---------------------------------------------------------------------------
// L3 output
// ---------------------------------------------------------------------------
void RemoteHost::tx(u32 dst_ip, const u8* l4, u32 l4_len, u8 proto) {
    IPhdr h{};
    h.ver_ihl = 0x45;
    h.len = (u16)(20 + l4_len);
    h.id = ++id_seq;
    h.ttl = 64;
    h.proto = proto;
    h.src = ip;
    h.dst = dst_ip;
    h.csum = 0;
    h.csum = ip_hdr_cksum(&h, 20);

    std::vector<u8> pkt;
    pkt.insert(pkt.end(), (u8*)&h, (u8*)&h + 20);
    pkt.insert(pkt.end(), l4, l4 + l4_len);

    if (dst_ip == k->net.ip) {                 // loopback straight to our stack
        k->net.ip_input(pkt.data(), (u32)pkt.size());
        return;
    }
    bool have_mac = false;
    for (int i = 0; i < 6; i++) if (peer_mac.b[i]) have_mac = true;
    if (!have_mac) {                           // can't happen after our ARP
        return;                                // drop; our TCP retransmits
    }
    EtherFrame fr;
    fr.dst = peer_mac; fr.src = nic->mac;
    fr.payload.push_back(1);
    fr.payload.insert(fr.payload.end(), pkt.begin(), pkt.end());
    tx_frames++;
    k->cable.transmit(nic, fr);
}
