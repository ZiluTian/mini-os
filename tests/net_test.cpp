// net_test.cpp - the network stack: checksums, ARP, the virtual cable, and
// end-to-end ICMP ping + UDP echo against the simulated remote host.
#include "test.h"
#include <cstring>

// ---------------------------------------------------------------------------
// checksums: the invariant every receive path uses (NetStack::ip_input and
// RemoteHost::ip_input) - with the checksum field zeroed, recomputing must
// reproduce the stored field, and corrupting any field must break it.
// Both cable ends run on the same host, so the check runs over the raw
// struct bytes in host byte order (no big-endian serialization involved).
// ---------------------------------------------------------------------------
TEST(checksum_ip_header_selfconsistent) {
    auto receiver_ok = [](IPhdr& h) {
        u16 ck = h.csum;
        h.csum = 0;
        return ip_hdr_cksum(&h, sizeof h) == ck;
    };
    IPhdr ip{};
    ip.ver_ihl = 0x45;
    ip.len     = sizeof ip;
    ip.ttl     = 64;
    ip.proto   = PROTO_TCP;
    ip.src     = 0xC0A80101u;
    ip.dst     = 0xC0A80102u;
    ip.csum    = 0;

    ip.csum = ip_hdr_cksum(&ip, sizeof ip);
    T_OK(ip.csum != 0);
    T_OK(receiver_ok(ip));                     // the kernel's ip_input accepts it
    u16 saved = ip.csum;
    ip.ttl = 63;                               // corrupt one field...
    T_OK(!receiver_ok(ip));
    ip.ttl = 64;
    ip.dst = 0xC0A80103u;                      // ...and another
    T_OK(!receiver_ok(ip));
    ip.dst = 0xC0A80102u;
    T_EQ(ip.csum, saved);
}

TEST(checksum_udp_l4_selfconsistent) {
    u32 self = 0xC0A80101u, peer = 0xC0A80102u;
    u8 datagram[12] = {0};
    UdpHdr h{};
    h.sp = 5555; h.dp = 7; h.len = 12; h.csum = 0;
    std::memcpy(datagram, &h, 8);
    datagram[8] = 0xDE; datagram[9] = 0xAD;
    datagram[10] = 0xBE; datagram[11] = 0xEF;

    h.csum = l4_cksum(PROTO_UDP, self, peer, 12, datagram, 12);
    T_OK(h.csum != 0);
    std::memcpy(datagram, &h, 8);

    // the kernel's L4 check (tcp_input/icmp_input and the remote host):
    // zero the csum field (datagram bytes 6-7), recompute over the full
    // 12-byte datagram with the same pseudo-header, compare.
    auto receiver_ok = [&](const u8* d, u32 s, u32 p) {
        u8 buf[12];
        std::memcpy(buf, d, 12);
        u16 ck = *(const u16*)(d + 6);
        buf[6] = 0; buf[7] = 0;
        return l4_cksum(PROTO_UDP, s, p, 12, buf, 12) == ck;
    };
    T_OK(receiver_ok(datagram, self, peer));
    u8 bad[12];
    std::memcpy(bad, datagram, 12);
    bad[8] ^= 0x01;                            // payload bit flip
    T_OK(!receiver_ok(bad, self, peer));
    T_OK(!receiver_ok(datagram, self, 0xC0A80103u));  // wrong pseudo-header
}

// ---------------------------------------------------------------------------
TEST(arp_table_add_find_expire) {
    ArpTable arp;
    MacAddr mac = MacAddr::parse("52:54:00:00:00:01");
    arp.add(0xC0A80101u, mac, /*now=*/0, /*ttl=*/100);

    MacAddr* f = arp.find(0xC0A80101u, 0);
    T_OK(f && *f == mac);
    T_OK(arp.find(0xC0A80101u, 100) != nullptr);   // expires_tick boundary
    T_OK(arp.find(0xC0A80101u, 101) == nullptr);   // expired
    T_OK(arp.find(0xC0A80102u, 0) == nullptr);     // unknown ip
}

// ---------------------------------------------------------------------------
TEST(cable_transmit_and_flush) {
    Nic a, b;
    a.mac = MacAddr::parse("aa:aa:aa:aa:aa:aa");
    b.mac = MacAddr::parse("bb:bb:bb:bb:bb:bb");
    VirtualCable cable;
    cable.attach(&a);
    cable.attach(&b);

    int delivered = 0;
    Nic* to = nullptr;
    cable.deliver = [&](Nic* n, const EtherFrame&) { delivered++; to = n; };

    EtherFrame f;
    f.dst = b.mac; f.src = a.mac;
    f.payload = { 1, 2, 3 };
    cable.transmit(&a, f);
    T_EQ((s64)cable.pending.size(), 1);            // queued, not delivered yet

    cable.flush();
    T_EQ(delivered, 1);
    T_OK(to == &b);
    T_EQ((s64)b.rx_frames, 1);
    T_EQ((s64)a.rx_frames, 0);                     // the sender is not echoed
}

TEST(mac_parse_str_roundtrip) {
    MacAddr m = MacAddr::parse("aa:bb:cc:dd:ee:ff");
    T_OK(m.str() == "aa:bb:cc:dd:ee:ff");
    T_OK(!m.is_broadcast());
    MacAddr bc = MacAddr::parse("ff:ff:ff:ff:ff:ff");
    T_OK(bc.is_broadcast());
}

// ---------------------------------------------------------------------------
// end-to-end ICMP ping to the remote host (ARP + ICMP echo over the cable)
// ---------------------------------------------------------------------------
TEST(ping_remote_host) {
    Booted b({ "ping 192.168.1.2", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "bytes from 192.168.1.2");
    T_HAS(b.out(), "time = ");
    T_LACKS(b.out(), "request timed out");
    // 4 pings -> the counter reaches 4
    T_HAS(b.out(), "4 bytes from 192.168.1.2");
}

// ---------------------------------------------------------------------------
// UDP echo: send to the remote host's echo port (7), get the same bytes back
// ---------------------------------------------------------------------------
TEST(udpecho_remote_host) {
    Booted b({ "udpecho hello", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "echo from 192.168.1.2:7: hello");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}
