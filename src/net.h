// net.h - the networking stack:
//   L2: NIC driver + virtual Ethernet cable (with optional "chaos" loss)
//   L3: ARP, IPv4 (headers + checksums + routing)
//   L4: ICMP (ping), UDP, TCP (handshake, seq/ack, retransmit, FIN)
//   L5: socket API (bind/listen/accept/connect/send/recv)
//   plus a simulated REMOTE HOST (its own mini-stack) attached to the cable.
#pragma once
#include "types.h"
#include <functional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// addresses & checksums
// ---------------------------------------------------------------------------
struct MacAddr {
    u8 b[6] = {0};
    bool operator==(const MacAddr& o) const { return memcmp(b, o.b, 6) == 0; }
    bool operator!=(const MacAddr& o) const { return !(*this == o); }
    bool is_broadcast() const {
        for (int i = 0; i < 6; i++) if (b[i] != 0xFF) return false;
        return true;
    }
    std::string str() const;
    static MacAddr parse(const char* s);
};

struct EtherFrame {
    MacAddr dst, src;
    std::vector<u8> payload;
};

u16 inet_cksum(const u8* p, u32 len, u32 init = 0);
u16 ip_hdr_cksum(const void* hdr, u32 len);
// l4 checksum; total_len is the upper-layer length used in the pseudo-header
// (TCP/ICMP: payload length, UDP: full datagram length incl. its 8-byte hdr)
u16 l4_cksum(u8 proto, u32 src, u32 dst, u32 total_len, const u8* hdr, u32 hdr_len);
u32  tcp_rand(u32 seed);

// ---------------------------------------------------------------------------
// protocol headers (packed, network byte order)
// ---------------------------------------------------------------------------
constexpr u8 PROTO_ICMP = 1, PROTO_TCP = 6, PROTO_UDP = 17;

struct IPhdr {                       // 20 bytes
    u8 ver_ihl;                      // 0x45
    u8 tos;
    u16 len;                         // total length (incl. this header)
    u16 id;
    u16 frag;
    u8 ttl;
    u8 proto;
    u16 csum;
    u32 src, dst;                    // network order
};
static_assert(sizeof(IPhdr) == 20, "IP header must be 20 bytes");

struct IcmpHdr {                     // 12 bytes (+ echo payload)
    u8 type;                         // 0 reply, 8 request
    u8 code;
    u16 csum;
    u16 id;
    u16 seq;
    u32 data;
};

struct UdpHdr {                      // 8 bytes
    u16 sp, dp;
    u16 len;                         // incl. this header
    u16 csum;
};

struct TcpHdr {                      // 16 bytes (window shrunk for the sim)
    u16 sp, dp;
    u32 seq, ack;
    u8 off;                          // dataoff<<4
    u8 flags;
    u16 csum;                        // wire offset 14
};
static_assert(sizeof(TcpHdr) == 16, "TCP header must be 16 bytes");
constexpr u8 TH_FIN = 1, TH_SYN = 2, TH_RST = 4, TH_PSH = 8, TH_ACK = 0x10;

// ---------------------------------------------------------------------------
// NIC + virtual cable
// ---------------------------------------------------------------------------
struct Nic {
    MacAddr mac;
    std::string ip;
    u64 rx_frames = 0, tx_frames = 0, rx_bytes = 0, tx_bytes = 0;
};

class VirtualCable {
public:
    struct Wire { Nic* to; EtherFrame f; };
    std::vector<Wire> pending;
    bool chaos = false;             // randomly drop frames (test retransmission)
    u8 chaos_pct = 20;
    std::function<void(Nic*, const EtherFrame&)> deliver;  // kernel hook

    void attach(Nic* n) { nics.push_back(n); }
    void transmit(Nic* from, const EtherFrame& f);         // queue for next tick
    void flush();                                          // deliver queued frames

private:
    std::vector<Nic*> nics;
};

// ---------------------------------------------------------------------------
// ARP
// ---------------------------------------------------------------------------
struct ArpTable {
    struct Ent { u32 ip; MacAddr mac; u64 expires_tick; };
    std::vector<Ent> t;
    MacAddr* find(u32 ip, u64 now);
    void add(u32 ip, const MacAddr& mac, u64 now, u64 ttl);
};

// ---------------------------------------------------------------------------
// sockets & TCP connections
// ---------------------------------------------------------------------------
struct TcpConn;
class NetStack;
class Kernel;

struct Socket {
    Kernel* k = nullptr;
    Task* owner = nullptr;
    int type = SOCK_STREAM;
    u16 lport = 0; u32 laddr = 0;    // bound
    u32 raddr = 0; u16 rport = 0;   // connected peer
    TcpConn* conn = nullptr;        // stream: the live connection
    std::vector<TcpConn*> pending;  // listener: estab conns waiting for accept()
    std::vector<u8> rx;             // delivered data
    size_t rx_off = 0;
    bool eof = false;               // stream: peer FIN received
    bool closed = false;
    Task* wait_rd = nullptr;
    Task* wait_acc = nullptr;
    Task* wait_ct = nullptr;
};

struct TcpConn {
    Kernel* k = nullptr;
    NetStack* net = nullptr;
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

// ---------------------------------------------------------------------------
// NetStack: our OS's protocol stack
// ---------------------------------------------------------------------------
class NetStack {
public:
    Kernel* k = nullptr;
    Nic* nic = nullptr;
    u32 ip = 0;
    u16 id_seq = 1000;

    ArpTable arp;
    std::vector<Socket*> socks;
    std::vector<TcpConn*> conns;
    struct PingWait { Task* t; u16 id; u32 dst; u64 t0; };
    std::vector<PingWait> pings;
    struct QueuedPkt { u32 dst; std::vector<u8> payload; u8 proto; u64 enq_tick; };
    std::vector<QueuedPkt> queued;   // ip packets waiting for an ARP resolution
    u32 ephemeral = 1024;

    u64 seg_tx = 0, seg_rx = 0, retrans = 0, dropped = 0;

    // input / housekeeping (kernel context)
    void input_frame(const EtherFrame& f);
    void arp_input(const u8* p, u32 len);
    void ip_input(const u8* payload, u32 len);
    void icmp_input(const u8* p, u32 len, u32 src_ip);
    void udp_input(const u8* p, u32 len);
    void tcp_input(const u8* p, u32 len, u32 src_ip);
    void on_tick();

    // output
    bool ip_output(u32 dst, const u8* l4, u32 l4_len, u8 proto);  // false = queued (ARP)
    void flush_queued(u32 dst);
    void arp_request(u32 ip);
    MacAddr* arp_find(u32 ip);
    void tcp_segment(TcpConn* c, const u8* data, u32 len, bool syn = false, bool fin = false, bool ack = true);

    // lookup / management
    u32 new_ephemeral();
    Socket* find_udp(u16 port);
    TcpConn* find_conn(u32 dip, u16 dport, u32 sip, u16 sport);
    TcpConn* find_listener(u16 lport);
    void free_socket(Socket* s);
    void free_conn(TcpConn* c);
    void close_socket(Socket* s);
    void socket_eof(TcpConn* c);
    void socket_established(TcpConn* c);
    s64 ping_start(u32 dst, Task* t);
    void drop_task(Task* t);          // a task died: forget any ping waiters
};

// ---------------------------------------------------------------------------
// RemoteHost: a second machine on the virtual cable.
// It runs its own minimal stack: ARP replies, ICMP echo, UDP echo (port 7),
// TCP HTTP server (port 80) and TCP echo (port 9).
// ---------------------------------------------------------------------------
class RemoteHost {
public:
    Kernel* k = nullptr;
    Nic* nic = nullptr;
    u32 ip = 0;

    struct RConn {
        u16 lport = 0; u32 rip = 0; u16 rport = 0;
        int state = 0;                 // 1 SYN_RCVD 4 ESTAB 6 CLOSING 7 DONE
        u32 iss = 0, rcv_nxt = 0, snd_nxt = 0;
        std::vector<u8> rx;
        bool fin_rx = false;
        bool responded = false;
        u64 created_tick = 0;
        u64 close_tick = 0;
    };
    std::vector<RConn*> conns;
    MacAddr peer_mac;
    u16 id_seq = 2000;
    u64 rx_frames = 0, tx_frames = 0;
    u64 icmp_replies = 0, udp_echoes = 0, http_hits = 0;

    void input_frame(const EtherFrame& f);
    void on_tick();
    void ip_input(const u8* payload, u32 len, u32 src);
    void tcp_input(const u8* p, u32 len, u32 src);
    void tcp_send(RConn* c, const u8* data, u32 len, bool syn, bool fin);
    void http_serve(RConn* c);
    static const u8* http_body(const std::string& path, u32& out_len);
    void tx(u32 dst_ip, const u8* l4, u32 l4_len, u8 proto);
};
