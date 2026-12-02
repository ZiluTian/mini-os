# Chapter 20 — Sockets, httpd & wget

Chapters 17–19 built the *wire*, the *protocols*, and the *state machine*.
This chapter builds the last layer — the **socket API** the programs see —
and the two programs that make it real: **`httpd`** (a server that serves
`/www` over TCP) and **`wget`** (a client that fetches a page). By the end
of this chapter, the OS can *serve and fetch an HTTP page over the
network*, and the whole stack — socket → TCP → IP → ARP → frame → cable →
frame → … → socket — has carried real bytes.

## A socket *is* a file

The socket API is `socket`, `bind`, `listen`, `accept`, `connect`,
`send`, `recv`, `close`. But *three* of those (`read`, `write`, `close`)
are *not* new syscalls — they are the *same* `read`/`write`/`close` from
Chapter 5/14, working on a *socket* because the socket's `File` carries the
**socket vtable** (`SOCK_VOPS`, syscall.cpp):

```cpp
static s64 sock_read_vop(File* f, Task* t, u8* buf, u32 n) {
    Socket* s = (Socket*)f->dev;
    if (!s->k) return -E_BADF;
    s64 r = s->k->do_recv(t, s, buf, n);
    if (r == File::FILE_BLOCK) t->blk_file = f;   // wake_task re-runs this
    return r;
}
static s64 sock_write_vop(File* f, Task* t, const u8* buf, u32 n) {
    Socket* s = (Socket*)f->dev;
    if (!s->k) return -E_BADF;
    return s->k->do_send(t, s, buf, n);
}
static s64 sock_lseek_vop(File*, s64, int) { return -E_IO; }
static void sock_close_vop(File* f) {
    Socket* s = (Socket*)f->dev;
    if (!s->k) return;
    if (f->refcnt == 1) s->k->net.close_socket(s);  // last close
    else s->closed = true;
}
const File::VOps SOCK_VOPS = { sock_read_vop, sock_write_vop, sock_lseek_vop, sock_close_vop };
```

`do_recv`/`do_send` (Chapter 18/19) are the *socket-level*
"get/put a byte" — they read from / write to the *connection's* `rx` buffer
and `tcp_segment`. `sc_read`/`sc_write` (Chapter 5) don't *know* it's a
socket — they call `f->vops->read(f, t, buf, n)`. **That is "everything is
a file," completed**: a *disk file*, a *device*, a *pipe*, and a *socket*
are all `File`s, differing only in their `vops`. A program does
`read(fd)` and it works on *all four*, because the *vtable* decides what
"read" means. (The `sock_close_vop`'s `refcnt == 1` check is the *last-close*
rule, Chapter 14/19: `close_socket` — which sends the *FIN*, Chapter 19 —
runs only when the *last* reference to the socket is closed.)

The *state* behind a socket fd is a `Socket` (net.h):

```cpp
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
```

- **`rx`** is the *delivered-data* buffer (the "the data is *here*, `recv`
  can read it" queue, Chapter 18/19).
- **`wait_rd` / `wait_acc` / `wait_ct`** are the *blocked-task* pointers
  (a task blocked in `recv` / `accept` / `connect`). They are the "who is
  waiting on me" the kernel *wakes* when data arrives / a connection
  establishes / the handshake completes (Chapter 4's `block_key`/`waiter`
  machinery, on a socket).
- **`pending`** (listener) is the queue of *established* connections
  waiting for an `accept`.
- **`eof`** (stream) is "the peer sent a FIN" → `recv` returns 0.

> **Design decision. *One* `Socket`, *one* fd, *one* `File`.** A socket is a
> `File` (with `SOCK_VOPS`) whose `dev` field is a `Socket*`. The *fd*
> (0–31, Chapter 5) points at the `File`; the `File` points at the `Socket`;
> the `Socket` points at the `TcpConn` (the *protocol* connection, Chapter
> 19). So the layering is *fd → File → Socket → TcpConn*: the *user* sees an
> fd, the *VFS* sees a File, the *socket layer* sees a Socket, the *TCP
> layer* sees a TcpConn. Each layer knows only the one below it. That is
> the "the abstraction is the *pointer chain*, not a *big class*" idea —
> the same as `File` → `UnixFs`/`Device` (Chapter 14). It keeps *each* layer
> independently testable (a test can drive a `Socket` without a `File`, or a
> `TcpConn` without a `Socket`).

## `socket`, `bind`, `listen`, `accept`

**`socket`** (`sc_socket`) creates a `Socket` and an fd:

```cpp
SResult Kernel::sc_socket(Task* t, s64 a0, s64 a1, s64, s64) {
    int type = (int)a0;
    u16 port = (u16)a1;
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return SResult{-(s64)E_BADF, nullptr};
    Socket* s = new Socket();
    s->k = this;
    s->owner = t;
    s->type = type;
    if (type == SOCK_DGRAM) {
        if (port) {
            for (auto* o : net.socks)
                if (o->type == SOCK_DGRAM && o->lport == port) { delete s; return SResult{-(s64)E_ADDRINUSE, nullptr}; }
            s->lport = port;
        }
        s->laddr = net.ip;
    }
    net.socks.push_back(s);
    int fd = alloc_fd(t);
    ...
    u8* p = kheap.alloc(sizeof(File));
    ...
    f->vops = &SOCK_VOPS;
    f->dev = s;
    ...
    t->fd[fd] = f;
    return SResult{fd, nullptr};
}
```

A `SOCK_DGRAM` socket can *bind* a port at creation (UDP, Chapter 18); a
`SOCK_STREAM` socket binds later (`bind`/`listen`). `alloc_fd` (Chapter 5)
hands out the lowest free fd; a full fd table → `-E_BADF`.

**`bind`** (`sc_bind`) sets the *local* port (the "I am *this* port"
claim), with an *address-in-use* check:

```cpp
u16 port = (u16)a1;
if (port == 0) return SResult{-(s64)E_BADF, nullptr};
for (auto* o : net.socks)
    if (o != s && o->lport == port && o->type == s->type)
        return SResult{-(s64)E_ADDRINUSE, nullptr};
s->lport = port;
s->laddr = net.ip;
return SResult{0, nullptr};
```

Two sockets of the *same* type can't share a port — `bind` of a *busy* port
fails with `-E_ADDRINUSE` (the "port busy" error `httpd` reports).

**`listen`** (`sc_listen`) turns a *bound* stream socket into a
**listener** (a `TcpConn` in state `1 LISTEN`, Chapter 19):

```cpp
if (!s->lport) s->lport = (u16)net.new_ephemeral();
for (auto* c : net.conns)
    if (c->is_listener && c->lport == s->lport)
        return SResult{-(s64)E_ADDRINUSE, nullptr};
TcpConn* L = new TcpConn();
L->k = this; L->net = &net;
L->lip = net.ip;
L->lport = s->lport;
L->state = 1;                            // LISTEN
L->is_listener = true;
L->sock = s;
L->created_tick = tick_;
net.conns.push_back(L);
return SResult{0, nullptr};
```

The listener is a *connection* that *isn't* a connection yet — it has a
port but no *peer* (no `rip`/`rport`). When a *SYN* arrives for that port
(Chapter 19), the kernel creates a *new* `TcpConn` (state `3 SYN_RCVD`) for
the *actual* connection, and — once it's `ESTABLISHED` — `socket_established`
*hand it to the listener's owner*.

**`accept`** (`sc_accept`) is the "give me the next established connection"
syscall. It *blocks* (the server waits for a client):

```cpp
SResult Kernel::sc_accept(Task* t, s64 a0, s64, s64, s64) {
    ...
    if (s->type != SOCK_STREAM) return SResult{-(s64)E_BADF, nullptr};
    if (!s->pending.empty()) {
        TcpConn* c = s->pending.front();
        s->pending.erase(s->pending.begin());
        return SResult{(s64)c->accept_fd, nullptr};
    }
    s->wait_acc = t;
    t->state = TASK_BLOCKED;
    t->block_reason = BLK_ACCEPT;
    t->block_key = (u64)s;
    return SResult{SC_BLOCKED, nullptr};
}
```

- **A connection is already established** (`s->pending` non-empty): *pop*
  it and return its `accept_fd` (the fd the *accepted* socket was given).
- **None yet**: *block* (`BLK_ACCEPT`) until one arrives.

The *accepted socket* is created by `socket_established` (net.cpp), which
runs when a connection reaches `ESTABLISHED`:

```cpp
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
                f->dev = (void*)cs;
                f->flags = O_RDWR;
                f->refcnt = 1;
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
```

- **A *new* `Socket`** (`cs`) is created *for the connection* (distinct from
  the *listener* `Socket` `L`). Its `conn` is the live `TcpConn` `c`; its
  `raddr`/`rport` are the *client's* address. (The *listener* and the
  *connection* are *different* sockets — the listener *accepts*, the
  connection *transfers*.)
- **A *new* fd** (`accept_fd`) is allocated for the owner and a *new*
  `File` (with `SOCK_VOPS`) is installed. So `accept` returns an *fd* — the
  program then `read`/`write`/`close` *that* fd (the connection), *not* the
  listener.
- **The connection is queued** (`L->pending.push_back(c)`) and a *blocked*
  `accept` is *woken* with `accept_fd` as the pending value. (If no `accept`
  is blocked, the connection just *waits* in `pending` for the next one.)

> **Design decision. *`accept` returns an *fd*, not a *connection*.*** The
> kernel's job is to *establish* the connection (the `TcpConn`, Chapter 19)
> and to *hand the program a way to talk to it* — an *fd*. The program
> doesn't see the `TcpConn`; it sees `accept_fd` and does `read`/`write`
> (via `SOCK_VOPS`). This is the "the *kernel* owns the *state*, the
> *program* owns the *handle*" split (the same as `open` returning an fd,
> not an `Inode*`). It also means the *listener* and the *connection* are
> *separate* fds: the server keeps the *listener* fd open (to accept *more*
> clients) and *closes* each *connection* fd when the transfer is done.

## `httpd`: a server

`httpd` (programs.cpp) is the *server* — a loop of `accept` → `read the
request` → `serve a file` → `send the response` → `close`:

```cpp
static TaskCo httpd_main(Task* me, int argc, const char** argv) {
    u16 port = 80;
    if (argc > 1 && is_num(argv[1])) port = (u16)strtoul(argv[1], nullptr, 10);

    SResult sf = co_await os::socket(me, SOCK_STREAM, port);
    ...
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
```

Walk it:

- **`socket` + `bind` + `listen`.** Claim the port (a *busy* port → "port
  busy", the `-E_ADDRINUSE`, above) and become a *listener*. The
  `httpd: listening on 0.0.0.0:80` line is the "I'm ready" banner.
- **`accept` (blocking).** *Wait* for a client. The `-EINTR` branch
  (a signal interrupted the `accept`) is the *re-entrant* rule (Chapter
  19): *retry* the `accept`, don't give up.
- **`read the request`.** `recv` in a loop (up to 8 tries, or until the
  request's `\r\n\r\n` terminator appears) — an HTTP request is *short*
  (`GET / HTTP/1.0\r\nHost: ...\r\n\r\n`), so a few `recv`s get it all.
  (A *stream* `recv` returns *however many bytes are buffered*, not
  "one request" — the *program* reassembles the request from the *byte
  stream*, using the `\r\n\r\n` as the "the header is done" marker. That
  "the *program* parses the *protocol*, the *kernel* delivers *bytes*" is
  the L5 vs. L4 split, Chapter 17.)
- **`parse` the path.** `GET <path> HTTP/...` → `path`. `/` →
  `/www/index.html`; `/foo` → `/www/foo`.
- **`serve` the file.** `u::file_read` (a *userland* helper that `open`s,
  `read`s, `close`s — the VFS, Chapter 14/15) reads the file into `body`.
  *If it fails* (`fr.i < 0`, e.g. the file doesn't exist) → a **404**
  response; *else* → a **200** with the body. (The *404* is where this
  chapter's *bug* lived — below.)
- **`send` the response.** `copyin` the response into a scratch buffer,
  then `send` in a loop (a *stream* `send` sends *as many bytes as fit*;
  the loop sends the *rest*). The response is *headers + body* (an
  `HTTP/1.0` response, `Content-Length`, `\r\n\r\n`, then the body).
- **`close` the connection.** `close(cfd)` → `SOCK_VOPS`'s `close` →
  `close_socket` → the *FIN* (Chapter 19) — the *server* signals "I'm
  done"; the *client*'s `recv` will get `0` (EOF) after it reads the
  body.

> **Design decision. *`httpd` is a *one-connection-at-a-time* server.*** It
> `accept`s a connection, *serves* it, *closes* it, and *loops* back to
> `accept`. It does *not* `fork` a *handler* per client (a real `httpd`
> would). The "serve one, then the next" is *fine* for a simulation whose
> traffic is *sequential* (one `wget` at a time), and it keeps the *server*
> a *single* coroutine (no *process* management in the *server*). The
> *honest* accounting (Chapter 23): "the `httpd` is *single-threaded* (one
> connection at a time); a concurrent server would `fork` a handler." That
> is the *named* simplification — not a *hidden* one.

## `wget`: a client

`wget` (programs.cpp) is the *client* — parse a URL, `connect`, `send` the
request, `recv` the response, *print the body*:

```cpp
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
        co_await u::w(me, "wget: unknown host ...\n");
        co_return SResult{1, nullptr};
    }

    SResult sf = co_await os::socket(me, SOCK_STREAM, 0);
    ...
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
    ...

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
```

Walk it:

- **Parse the URL.** `http://host:port/path` → `host`, `port` (default 80),
  `path` (default `/`). (A *userland* URL parser — the *program* parses the
  *URL*, the *kernel* resolves the *name*.)
- **`resolve` the host** (via `/etc/hosts`, Chapter 18) → an IP. (A *literal*
  IP is accepted directly.)
- **`socket` + `connect`.** `connect` (Chapter 19) does the *handshake*
  (SYN/SYN-ACK/ACK) and *blocks* until `ESTABLISHED` (or `-E_TIMEDOUT` /
  `-E_CONNREFUSED`). For `localhost` (127.x), the handshake is *synchronous*
  (Chapter 19's loopback shortcut) — `connect` returns *immediately*.
- **`send` the request.** `GET <path> HTTP/1.0\r\nHost: <host>\r\n\r\n`.
- **`recv` the response** in a loop, *until `recv` returns `0`* (the
  server's *FIN*, Chapter 19). The *whole* response (headers + body) is
  accumulated.
- **Strip the headers.** `find("\r\n\r\n")` → the body is *after* the
  header terminator. *Print* the body. (The *program* parses the *HTTP
  response*; the *kernel* just delivered *bytes*.)

> **Design decision. *`wget` reads until *EOF* (`recv == 0`), not until
> `Content-Length`.*** A *real* HTTP client reads exactly
> `Content-Length` bytes (or until the connection closes, for
> `Connection: close`). `wget` reads *until the FIN* (the server *closes*
  the connection after the response, Chapter 19), which is *simpler* and
  *correct* for an `HTTP/1.0` `Connection: close` response (the server's
  `httpd` *does* close, above). The *honest* accounting: "the `wget`
  relies on the *server closing* (it doesn't parse `Content-Length`)" —
  which is fine because the *server* (`httpd`) *always* closes. (A
  *keep-alive* server, which *reuses* the connection, would *break* this
  `wget` — but we don't build a keep-alive server, Chapter 23.)

## The 404 horror story (the double-negation bug)

Here is the bug Chapter 2 promised — "the best bug in this book." It is
the *single most important convention* in this codebase (Chapter 2:
*failure returns `-errno`*) **applied *twice***.

**The setup.** `httpd` serves files from `/www`. A request for a file that
*doesn't exist* (e.g. `GET /nope`) should get a **404**. The *serve* path
is:

```cpp
std::string body;
SResult fr = co_await u::file_read(me, fpath.c_str(), body);
if (fr.i < 0) {
    resp = "HTTP/1.0 404 Not Found\r\n...";
} else {
    resp = "HTTP/1.0 200 OK\r\n..." + body;
}
```

So the *whole* 404 logic hinges on `file_read` returning a **negative**
value when the file *doesn't exist*. `file_read` (a *userland* helper,
`u.h`) does an `open` and *checks* the result:

```cpp
// u::file_read (simplified)
inline TaskCo file_read(Task* me, const char* path, std::string& out) {
    SResult o = co_await u::openf(me, path, O_RDONLY);
    if (o.i < 0) co_return o;      // propagate the (negative) errno
    ... read ... close ...
}
```

It checks `o.i < 0` — *"is this a failure?"* — and *propagates* the value.
That check is *only* correct if `open` returns a *negative* errno on
failure. And `open` *does*… *usually*. Here is where it *didn't*.

**The bug.** The *first* `sc_open` (syscall.cpp) looked like this:

```cpp
int r = fs->open_file(t->cwd, fs_path.c_str(), flags, &ino);
if (r) return SResult{-r, nullptr};     // BUG: double negation
```

The *filesystem* layer (`UnixFs::open_file`, Chapter 15) *already* returns
*negative* errnos on failure (`-E_NOENT = -2` for a missing file). The
syscall layer, *following Chapter 2's "failure is `-errno`"* rule,
*negated* it *again*: `-(-2) = +2`. So `open("/www/nope")` returned
**`+2`** — a *positive* value — to the caller.

**The symptom.** `wget http://localhost/nope`:

- `file_read` checks `o.i < 0` → `+2 < 0` is *false* → **"success."**
- It then does `read(fd = 2, ...)` — but *fd 2 is not a file*; it's
  **stderr** (the *console*, Chapter 6). So `httpd` *blocked in a `read` on
  the console*, *waiting for input that never came*.
- `httpd` never sent a *response*; `wget`'s `recv` *blocked* (no FIN).
- **The 404 test *hung*.** No `404`, no *error* — just a *hang*.

**The forensics.** The *hang* was the *clue*. A test that *expected* a 404
*never returned* — that meant `httpd` was *stuck*, not *wrong*. `ps`
showed `httpd` in state `S` (blocked), and the *block* was on *fd 2*
(the console) — *not* on a *socket*. "Why is `httpd` *reading the
console*?" It *wasn't* — it *thought* it was reading *`/www/nope`*. The
`open` had returned *`+2`* (a *valid fd number*), and `+2` *was* the
console (stderr). The *double negation* had turned *"`/www/nope` doesn't
exist"* into *"here's fd 2 (the console) — go ahead and read it."*

**The fix.** *Pass the errno through, don't re-negate it*:

```cpp
int r = fs->open_file(t->cwd, fs_path.c_str(), flags, &ino);
if (r) return SResult{(s64)r, nullptr};      // fs errors are negative errnos
```

(`r` is *already* negative; `(s64)r` just *widens* it to the `s64` the
`SResult` wants — *no* negation.) And *audit the *other* syscall sites*
that *forward a filesystem errno* — there were *eight more* with the same
double-negation (the "9 syscall sites" of the fix): `sc_mkdir`,
`sc_rmdir`, `sc_unlink`, `sc_rename`, `sc_chdir`, `sc_stat`, `sc_getcwd`,
`sc_resolve`. Each now does `return SResult{(s64)r, nullptr};` (pass the
*negative* errno through). (The *moral* is the Chapter 2 convention, made
*sharp*: **when *two* layers share an error convention, *only one* of them
applies the sign.** The *filesystem* returns `-errno`; the *syscall* layer
*passes it through*; *nobody* re-negates. A *double* negation turns a
*failure* into a *small positive number* — which is *exactly* the "mistake
a failure for a success" the negative-errno convention was *designed* to
prevent. The convention *worked*; the *bug* was *applying it twice*.)

> **Pitfall we hit — the double negation.** (See the story above.) The *one-line*
> takeaway: **a function that *returns* an already-negative errno must
> *pass it through*, not *negate* it.** The *tell* is a *hang* (not a
> *wrong answer*) in a test that *expected* an *error*: the *error* became a
> *valid-looking fd* (`+2` = the console), and the program *blocked* reading
> it. If the double-negation had produced a *larger* positive (not a valid
> fd), the *read* would have failed *loudly* (an `E_BADF`); but `-2 → +2`
> landed *exactly* on a *live* fd (the console), so the failure was *silent*
> and *blocking*. **A *negative* errno that gets *double*-negated into a
> *small positive* is the *worst* kind of bug — it *looks like a
> success*, and the "success" is a *live, blocking* fd.**

## The whole transfer, end to end

`wget http://localhost/` (a *loopback* transfer, *both* ends in *this*
OS), step by step, across *every* layer:

1. **`wget`**: `resolve("localhost")` → `127.0.0.1` (`/etc/hosts`).
   `socket(SOCK_STREAM)`. `connect(127.0.0.1, 80)` → (loopback rewrite,
   Chapter 17/19) the *SYN* is *delivered synchronously* to `httpd`'s
   listener. `httpd` (in its `accept`) gets *woken* (the connection
   established, `socket_established`). `wget`'s `connect` returns (the
   handshake is *done* — the *synchronous* loopback).
2. **`wget`**: `send("GET / HTTP/1.0\r\n...")` → `tcp_segment` → `ip_output`
   (loopback → `ip_input`) → `tcp_input` (in-order) → `httpd`'s `recv`
   *woken* → `httpd` *reads* the request.
3. **`httpd`**: `file_read("/www/index.html")` → *200* + body. `send(resp)`
   → `tcp_segment` → … → `wget`'s `recv` *woken*.
4. **`httpd`**: `close(cfd)` → *FIN*. **`wget`**: `recv` → *body*, then
   *`0`* (the FIN) → *strip headers*, *print* the body. `close(fd)` →
   *FIN* back. Both connections *close* (Chapter 19's `CLOSING → DONE`).

*Every* byte crossed the *whole* stack — socket → TCP (seq/ack, retransmit-
*able*) → IP (checksum, loopback) → ARP (resolved) → frame → cable → frame
→ … → socket — and came back *in order*, *complete*, and *ACKed*. That is
the OS *serving and fetching a page over the network*, and it is the
*payoff* of Parts IV and V.

> **Run it.** Boot, start `httpd` in the background, and *fetch*:
>
> ```
> mini-os:/$ httpd 80 &
> [1] started (pid 2)
> httpd: listening on 0.0.0.0:80
> mini-os:/$ wget http://localhost/
>   +------------------------------------+
>   |  hello from /www on the MIN-OS    |
>   |  disk-backed unix fs, tcp over a  |
>   |  virtual ethernet, c++20 kernel   |
>   +------------------------------------+
>   this page was served by the httpd
>   program running in this kernel.
> mini-os:/$ wget http://localhost/nope
> not found
> mini-os:/$ netstat
> eth0 192.168.1.1 (52:54:00:00:00:01)
>   frames: tx 12 rx 12 | bytes: tx 1800 rx 1800
>   tcp: tx 8 rx 8 retrans 0 dropped 0
>   sockets 2 conns 0 arp entries 1
>   remote host: icmp 0 udp-echo 0 http 0
> ```
>
> (`wget http://localhost/` served *our* `/www/index.html` (the *disk-backed*
> file, Chapter 15). `wget http://localhost/nope` got the *404* (`not
> found` — the *fixed* path, above; before the fix, this *hung*). Now *talk
> to the *remote host***: `wget http://remote/` fetches the *remote*
> machine's page (its *own* `http_serve`, net_remote.cpp) over the *real*
> cable (with *ARP*, *checksums*, and *retransmit*):
>
> ```
> mini-os:/$ wget http://remote/
>   +-------------------------------------+
>   |  hello from the REMOTE HOST         |
>   |  192.168.1.2, the other end of the  |
>   |  virtual ethernet cable             |
>   +-------------------------------------+
>   this page was served by its own
>   mini TCP stack (port 80).
> ```
>
> *That* is the *whole* network part, in one `wget`.)

> **Your move.**
> 1. *Why* does `httpd` *loop* on `recv` (up to 8 tries) to read the
>    *request*, but `wget` *loops* on `recv` *until `0`* to read the
>    *response*? (A *request* is a *short, fixed-shape* message — the
>    *terminator* is `\r\n\r\n` (the *header* is done), so `httpd` stops
>    when it *sees* the terminator (it doesn't need the *whole* connection
>    to close). A *response* is *variable* (headers + an *arbitrary* body)
>    and the *server* signals "I'm done" by *closing* (the FIN), so `wget`
>    reads *until EOF* (`recv == 0`). The *request* is *delimited*; the
>    *response* is *closed*.)
> 2. `httpd` serves `/www/index.html` for `GET /` but *nothing* else. What
>    would you change to serve *any* file under `/www` (e.g. `/www/a/b.html`)?
>    (The *path* logic: `fpath = (path == "/") ? "/www/index.html" : "/www"
>    + path` *already* does that — `GET /a/b.html` → `fpath = /www/a/b.html`,
>    and `file_read` *opens* it (the VFS, Chapter 15). So *it already
>    serves any file under `/www`* — the "only `index.html`" is just that
>    *only* `index.html` *exists* in `/www` at boot (Chapter 15's `populate`).
>    To serve *more*, *create* more files in `/www` (e.g. `echo hi >
>    /www/hi.txt`, then `wget http://localhost/hi.txt` — the `httpd`
>    *already* handles it).)
> 3. The *double-negation* bug produced `+2` (a *valid* fd, the console).
>    *Why* did it *hang* (rather than, say, *crash* or *return a wrong
>    page*)? (Because `read` on a *console* (a *blocking* device, Chapter
>    6) *blocks* until *input* arrives. `httpd`'s `read(fd=2)` *blocked*
>    (no one was typing), so `httpd` *never* got to the `send` (the
>    response). A *wrong page* would need the `read` to *succeed* with
>    *garbage*; but the console *blocks* (it doesn't return *garbage*), so
>    the failure was a *hang*, not a *corruption*. If `fd 2` had been a
>    *file* (not a *blocking* device), the `read` would have *returned*
>    (the file's bytes), and `httpd` would have served a *wrong page* —
>    *louder*, but *wrong*. The *console's* *blocking* made it a *silent*
>    *hang*.)

Next: [Chapter 21 — Testing an OS](ch21-testing-an-os.html).
