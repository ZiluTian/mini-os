# Chapter 21 — Testing an OS

Every other chapter in this book said *run it* and showed you the output.
This chapter turns that around: we build the machine that *watches you
run it*. An OS is the hardest thing to test you will ever test, because
there is *nothing underneath it to test it from* — no host OS to run the
test harness on, no debugger to attach to, no "system monitor" to peek
with. And the bugs it throws are not the bugs your other programs throw:
an OS bug does not usually *crash*. It *hangs*, or it *leaks a state*, or
it returns a *wrong-looking-right answer once in a while*.

The answer this book's build found: **test the machine, not the code.**
Boot the *entire kernel* — scheduler, MMU, filesystem, network stack,
shell — as a C++ component inside a test process, feed it a *script* of
commands the way you would type them, and then assert on two things:
*what it said* (the console) and *what it is* (its internal state). This
chapter is the 42-test suite that proved Parts I–V, and the three real
bugs it caught.

## What a test can see

Two windows. The first is the *console*: every byte the kernel prints
goes through a `ConsoleSink` (kernel.h) — the host terminal in a demo
run, and an *in-memory string* in a test:

```cpp
// kernel.h
struct ConsoleSink {
    virtual void write(const char* s, size_t n) = 0;
};
struct MemSink : ConsoleSink {
    std::string buf;
    void write(const char* s, size_t n) override { buf.append(s, n); }
};
```

The second window is *internal state* — and here the simulation pays for
itself. Because the kernel is a plain C++ class (`class Kernel`), a test
holds a *pointer to the running OS* and can ask it anything:

```cpp
Task* sh = b.k->task(1);              // the shell's PCB
b.k->live_tasks();                    // how many tasks are still alive
b.k->ticks();                         // the simulated clock
b.k->cable.chaos = true;              // (yes) you can touch the *wire*
b.k->net.retrans;                     // the TCP retransmit counter
```

A real kernel test lab (QEMU + GDB + eBPF) can get most of this; a
simulated one gets it *in the same address space, with no protocol in
between*. That is the whole testing strategy: **a hybrid of black box
(assert the console text) and white box (assert the counters)**, and the
split is deliberate — *the console is what a user sees; the state is
what the machine actually did*. A `wget` that prints the right page *and*
leaks a blocked task has passed the first half and failed the second.

## The micro framework

The suite has no framework beyond a *registry* and a *macro*
(tests/test.h). A test is a function registered at program start:

```cpp
struct TestCase { const char* name; void (*fn)(); };
inline std::vector<TestCase>& test_registry() {
    static std::vector<TestCase> r;
    return r;
}

#define TEST(name)                                                              \
    static void test_##name();                                                  \
    static const bool reg_##name =                                              \
        (test_registry().push_back({#name, test_##name}), true);                \
    static void test_##name()
```

(See what the `static const bool` line does: the compiler *initializes*
it before `main`, and the initializer *registers* the test. No
`main`-side bookkeeping, no build system involvement — a new test file
is picked up by the glob in `CMakeLists.txt` and registers itself.)

The assertions, all of them:

```cpp
T_OK(cond)                    // true
T_EQ(got, want)               // equal (prints both on failure)
T_HAS(output, "needle")       // the console *contains* the needle
T_LACKS(output, "needle")     // the console *lacks* the needle
```

`T_HAS`/`T_LACKS` look strange until you remember what an OS *is* here:
a machine that *talks*. "`ping` worked" means the console contains
`"bytes from 192.168.1.2"`; "the zombie was reaped" means `ps` *lacks*
a `Z`. Black-box assertions on *strings* are the OS equivalent of
`assert(resp.status == 200)` — coarse, but they assert *the behavior*,
not the implementation.

And the runner (tests/main.cpp) is sixteen lines:

```cpp
int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // unbuffered: output survives a crash
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0, failed = 0;
    for (auto& tc : test_registry()) {
        if (filter && !std::strstr(tc.name, filter)) continue;
        int before = g_fail_count();
        std::printf("[ RUN  ] %s\n", tc.name);
        tc.fn();
        bool ok = (g_fail_count() == before);
        std::printf("  %s %s\n", ok ? "PASS" : "FAIL", tc.name);
        ...
    }
    std::printf("\n%d test(s) run, %d failure(s)\n", ran, failed);
    return failed ? 1 : 0;
}
```

Two details worth stealing: `setvbuf(_IONBF)` — if a test *crashes*,
everything printed so far is already *on the screen* (you can see exactly
which test died and what it said); and the *filter* argument —
`mini-os-tests httpd` runs only the tests whose names contain `httpd`,
which is how you iterate on one chapter's tests without waiting for the
other 38.

## `Booted`: the OS as a test fixture

The heart of the harness is a struct that *boots a whole mini-os*
(tests/test.h):

```cpp
struct Booted {
    MemSink sink;
    Kernel* k = nullptr;

    Booted(std::vector<std::string> input, const char* disk = "ram",
           u64 max_ticks = 60000, bool quiet = true) {
        Kernel::Options opt;
        opt.sink = &sink;
        opt.hw_threads = false;
        opt.quiet = quiet;
        opt.disk_path = disk;
        opt.input = std::move(input);
        opt.max_ticks = max_ticks;
        k = new Kernel(opt);
    }
    ~Booted() { if (k) delete k; }

    int boot() { return k ? k->boot() : -1; }
    void run() { if (k) k->run(); }
    const std::string& out() const { return sink.buf; }
};
```

Read the constructor like a spec:

- **`input` is the *user*.** The vector of lines is what a person would
  have typed at the console — `"httpd 8080 &"`, `"wget http://127.0.0.1:8080/"`,
  `"exit"`. The kernel's input ring (Chapter 6) consumes them as if they
  had been keystrokes. *A test is a scripted session*, and nothing else.
- **`hw_threads = false`.** No timer thread, no keyboard thread: the run
  loop *synthesizes ticks itself* (the `timer_wake` machinery, Chapter
  4). There is *no wall clock in the test* — the same script runs the
  same *tick sequence*, every time, on every machine. That single flag is
  what makes `T_EQ(ms, ticks * 10)` below *assertable at all*.
- **`disk = "ram"`.** A throwaway disk image built in memory — the
  filesystem under test starts *fresh* every run (the one persistence
  test passes a *real* path instead; see `fs_disk_persistence_roundtrip`).
- **`max_ticks` is a *watchdog*.** After N ticks the kernel halts on its
  own. The default 60 000 (10 simulated minutes) is generous; a test that
  needs to catch a *hang* sets a small one. More on this in a moment.

The typical test is then three lines:

```cpp
TEST(ping_remote_host) {
    Booted b({ "ping 192.168.1.2", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "bytes from 192.168.1.2");
    T_HAS(b.out(), "time = ");
    T_LACKS(b.out(), "request timed out");
    T_HAS(b.out(), "4 bytes from 192.168.1.2");
}
```

Ping *four* times over the real cable (ARP first, Chapter 17), and the
assertions are: *it answered* (`bytes from`), *it measured something*
(`time = `), *it never timed out*, and *all four* got through (`4 bytes
from` — the *last* packet, whose line only prints if 1–3 also did).
Four assertions, one behavior: "ICMP echo against a live peer works."
*That* is the granularity a test should have — a behavior, not a line.

## Determinism: the clock *is* the tick counter

Because ticks are synthesized (not read from a hardware clock), the
*clock* is arithmetic on the tick counter (Chapter 4: `now_ms = ticks *
10`). A test can *verify the arithmetic*:

```cpp
TEST(sleep_and_simulated_clock) {
    Booted b({ "sleep 250", "date", "exit" });
    T_OK(boot_and_run(b));
    long ms = 0, ticks = 0;
    T_OK(parse_clock(b.out(), ms, ticks));    // "mini-os clock: <ms> ms uptime (<ticks> ticks)"
    T_OK(ticks >= 25);                        // 250 ms == 25 ticks, plus boot overhead
    T_EQ(ms, ticks * 10);                     // the clock is the tick counter x 10 ms
}
```

`T_OK(ticks >= 25)` is *loose* (boot does a few ticks of its own);
`T_EQ(ms, ticks * 10)` is *exact* (the clock is *defined* to be
`ticks*10`). **Assert exactly what is *invariant*, and loosely what is
only *tended to hold*** — the distinction is the whole craft of writing
tests that are *deterministic* yet *not brittle*. (A test that fails when
the boot banner grows a line is a *lie* that wears a test's clothes.)

## Two tiers of test

**Tier 1: the subsystem.** Boot *nothing*; drive the structure directly.
Fast, precise, and the place to assert *boundary* behavior that a whole-OS
session would never happen to hit:

```cpp
TEST(arp_table_add_find_expire) {
    ArpTable arp;
    MacAddr mac = MacAddr::parse("52:54:00:00:00:01");
    arp.add(0xC0A80101u, mac, /*now=*/0, /*ttl=*/100);
    T_OK(arp.find(0xC0A80101u, 0) != nullptr);
    T_OK(arp.find(0xC0A80101u, 100) != nullptr);   // expires_tick boundary
    T_OK(arp.find(0xC0A80101u, 101) == nullptr);   // expired
    T_OK(arp.find(0xC0A80102u, 0) == nullptr);     // unknown ip
}
```

Note *the second-to-last line*: the entry is *alive at exactly* `ttl`
ticks old, and *dead one tick later*. The `<=` vs `<` in
`find()`'s expiry check is *exactly the kind of off-by-one that a
whole-OS test never sees* (a real session's ARP entry is consulted
*seconds* from its insertion, never *exactly* at its deadline). Subsystem
tests exist to check the *edges*; whole-OS tests check the *behavior*.

The checksum family is the same tier, and it tests the *receiver's*
side of the Chapter 17 math — including the pseudo-header:

```cpp
// zero the csum field, recompute over the full datagram, compare:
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
```

The *last* assertion is the subtle one: flip *no byte of the UDP
datagram* and change only the *source IP in the pseudo-header* — the
checksum must still fail. That is the point of the pseudo-header (a
corrupted IP header must invalidate the L4 checksum), and a test that
omits it would happily pass a stack whose `l4_cksum` *ignores* `src`.

**Tier 2: the whole OS.** Boot the kernel, feed a script, assert the
session. These are slow (each one boots 32 MB of RAM, formats a disk,
starts a shell) and *imprecise* (they see the world through the console
and a few counters) — but they are the only tests that catch *the
interactions*: shell + fork + exec + pipe + filesystem, in the same tick
sequence, in the same kernel. `httpd_wget_loopback` is the flagship:

```cpp
TEST(httpd_wget_loopback) {
    Booted b({ "httpd 8080 &", "sleep 100",
               "wget http://127.0.0.1:8080/", "exit" }, "ram", 30000);
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "httpd: listening on 0.0.0.0:8080");
    T_HAS(b.out(), "hello from /www");
    T_LACKS(b.out(), "wget: connect failed");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}
```

One test, *seven* subsystems exercised: the shell's background job
(Chapter 16), the TCP listener (Chapter 19), the loopback rewrite
(Chapter 17), the socket fd hand-out (Chapter 20), the VFS read of
`/www/index.html` (Chapter 15), the kernel heap that holds it all
(Chapter 9), and the *clean power-off* at the end (the last two lines —
next section).

## The invariant: a clean power-off *is* a test

Almost every whole-OS test ends with the same two lines:

```cpp
T_OK(!b.k->task(1));                  // the shell exited and was reaped
T_EQ((s64)b.k->live_tasks(), 0);      // nobody leaked
```

`live_tasks()` (kernel.h) counts the tasks that are *not* `DEAD` and *not*
`ZOMBIE`:

```cpp
// task.h
bool live() const { return state != TASK_DEAD && state != TASK_ZOMBIE; }
```

Read that *carefully* — it defines *two* different leak classes, and the
two assertions cover *two* different failure modes:

- **A task that never dies** (blocked forever in a pipe, a socket whose
  peer never FINs, a coroutine that lost its resume). It is *live* — the
  count is nonzero — and the test fails *even though the console looks
  perfect*. This is the "the OS *works*, but every session leaks one
  task, and after a week of sessions the task table is full" bug:
  *invisible in the output, fatal in the state*.
- **A zombie** (a child that died but was never `waitpid`-ed). It is
  *not* live — the count is *zero* — so `live_tasks()` **cannot** catch
  it. A zombie leak needs a *console* assertion: `ps` must *lack* a `Z`
  row (that is exactly the assertion family that caught the Chapter 16
  Ctrl+C bug, below). *No single assertion catches both; the pair does.*

That is why the invariant is *two lines*, not one. "The machine powered
off clean" means: *the shell is gone, every child is reaped, and nothing
is still running*. An OS that *always hangs on shutdown* is not a working
OS, whatever its `ls` prints.

## The watchdog: a hang is a *failure*, not an infinite loop

The third line of defense is the *tick budget* (`opt.max_ticks`). When
the kernel's tick counter passes it, the run loop prints and halts:

```cpp
// kernel.cpp, run loop
if (opt.max_ticks && tick_ > opt.max_ticks) {
    kprint("!! watchdog: max ticks (%llu) exceeded, halting\n",
           (unsigned long long)opt.max_ticks);
    halted_ = true;
}
```

The test that pins this down:

```cpp
TEST(watchdog_halt) {
    Booted b({ "sleep 30000", "exit" }, "ram", /*max_ticks=*/300);
    T_EQ(b.boot(), 0);
    b.run();
    T_HAS(b.out(), "watchdog");        // halted by the tick budget, not by input
    T_OK(b.k->ticks() <= 310);
}
```

`sleep 30000` asks for 3 000 ticks; the budget is 300. The session *cannot
finish* — so the test asserts the *halt* (the `"watchdog"` line) instead.
And *this* is what makes the worst bug class testable: **a hang.**
Chapter 20's double-negation bug did not crash, did not print an error,
did not return a wrong value the test could compare. It made `httpd`
block *forever* reading the console (fd 2). The `httpd_404_for_missing_path`
test did not fail *fast* — it ran *until the tick budget ran out*, and
*then* failed (no `"not found"` in the output). Without `max_ticks`, that
test would have been an *infinite loop*, and the bug would have been
"the test suite takes a while." **A budget turns a hang into a failure;
a failure is a thing you can fix.**

## The 42 tests

The full inventory (six files, 42 tests):

| File | Tests | What it proves |
| --- | --- | --- |
| `sched_test.cpp` | 5 | the simulated clock; round-robin under load; many background jobs; the tick watchdog; direct syscall dispatch + a SIGKILL delivered before the first step |
| `memory_test.cpp` | 10 | physical alloc/free/exhaustion/refcount; kernel-heap alloc, forward-coalesce, OOM + guard page; page-table map & clone, multiple regions; text-pool share/release & distinct programs |
| `process_test.cpp` | 7 | the init PCB right after boot; `getpid`/`getppid`; SIGKILL/SIGTERM default actions; fork+exec+wait (the `stress 4` program); a background job's full lifecycle; the `jobs` builtin |
| `fs_test.cpp` | 9 | mkdir/create/write/read; path resolution; `readdir`; rename/unlink; `rmdir` empty & nonempty; a 256 KB file across *direct and indirect* blocks; **disk persistence** (format, write, *reopen the image*, read back — the one test that uses a *real* file, in the temp dir); the boot-seeded std tree; the shell's `>>` append |
| `net_test.cpp` | 7 | the checksums (IP self-consistency; UDP L4 + pseudo-header); the ARP table (add/find/**expiry boundary**); the cable (transmit → *next-tick* flush); MAC parsing; **end-to-end** ping and udpecho over the real virtual cable |
| `integration_test.cpp` | 4 | `httpd` + `wget` over loopback TCP; the **404** for a missing path; a pipeline (`echo abc123 \| cat`); redirection (`> file` then `cat file`) |

Notice the *shape*: the pyramid is *wide at the bottom* (subsystem tests
are cheap and cover the *edges*) and *narrow at the top* (four
whole-system tests cover the *interactions*). You do not get that shape
by accident — the subsystem tests exist *because* the build's bugs kept
living in the edges (the `+HDR` coalesce stride, Chapter 9; the parent
PTE, Chapter 10; the ARP boundary, above).

## The three real bugs the suite caught

The README's promise: "… including the three real bugs that only the test
suite caught." Here they are, in order of discovery, with the *test*
each one broke.

**1. `waitpid` read the zombie *after* freeing it (Chapter 13).**
The first `sc_waitpid` did `tp.reset(); return SResult{c->pid,
(u8*)c->exit_code};` — it reset the `unique_ptr` slot *before* reading
`c->pid` and `c->exit_code`. The destructor ran; the read was on *freed
memory*. The test that caught it was the fork+exec+wait family
(`fork_exec_wait_stress` and friends) — and it did *not* catch it as a
crash. Freed memory *usually still holds the old values*, so the suite
failed *occasionally*, with a *wrong PID or exit code*: "waitpid returned
the wrong status — sometimes." A **use-after-free that looks like
flakiness** is the most expensive bug shape there is, because the
obvious response to "flaky" is "rerun it" — and the rerun *passes*. The
fix was the *capture-then-release* pattern: copy `pid` and `code` into
locals, *then* `tp.reset()`, then return the locals. *Lesson: a test that
fails 1-in-50 has found a memory bug; do not rerun it — bisect it.*

**2. The shell's `waitpid` loop gave up on `-EINTR` (Chapter 16).**
The first foreground-wait loop was `if (r.i <= 0) break;` — and `-EINTR`
*is* `< 0`. Ctrl+C during a long job killed the job (the signal handler
ran, Chapter 13), interrupted the shell's blocked `waitpid` (`-EINTR`),
and the loop *broke without reaping the child*. The console was *perfect*
(prompt returned, job gone from `jobs`) — but the killed child sat as a
**zombie** until the shell itself exited. This is the bug the *zombie*
half of the invariant exists for (above: `live_tasks()` cannot see a
zombie — `ps` *can*): the catching assertion was "`ps` shows no `Z`"
after an interrupted job. The fix is one branch: `if (r.i == -(s64)E_INTR)
continue;` — *a signal during a wait means "retry the wait," never "no
more children."* **Lesson: a *state leak* (a zombie) is invisible in the
happy-path output; only a *lifecycle* assertion — "after this sequence,
the machine is back to what it was" — can see it.**

**3. The double negation: `open` returned the *console* (Chapter 20).**
`sc_open` did `return SResult{-r, nullptr}` on a *negative* `r` from the
filesystem — `-(-E_NOENT)` = `+2`. `httpd`'s 404 path *thought* it had
opened fd 2, and fd 2 *is* the console: `httpd` blocked *forever* reading
it, and `httpd_404_for_missing_path` hung *until the watchdog* (above)
turned the hang into a failure. Fix: `return SResult{(s64)r, nullptr};`
(pass the negative errno *through*) — plus an audit of the *other eight*
syscall sites that forward a filesystem errno. **Lesson: the *watchdog*
is what makes this bug a test result at all. And the *double* in
"double-negation" is the whole story: two layers, one convention, applied
*twice*.**

The common thread: **all three are *state* bugs, not *logic* bugs.**
"Read a freed pointer," "forget one branch of a retry loop," "flip a
sign that is already negative" — none of them is visible in a function's
*input/output* on a *clean run*. All three are caught by *running the
machine long enough and asking it what it is* at the end. A code review
can find them (a good one would); the test suite finds them *regardless
of who is reading*.

## Run it

```
.\scripts\run-tests.ps1
```

(builds if needed, then runs `build\Release\mini-os-tests.exe`) — and the
whole suite:

```
[ RUN  ] sleep_and_simulated_clock
  PASS sleep_and_simulated_clock
[ RUN  ] stress_round_robin
  PASS stress_round_robin
...
[ RUN  ] httpd_wget_loopback
  PASS httpd_wget_loopback
[ RUN  ] httpd_404_for_missing_path
  PASS httpd_404_for_missing_path
[ RUN  ] pipeline_echo_cat
  PASS pipeline_echo_cat
[ RUN  ] redirection_write_then_read
  PASS redirection_write_then_read

42 test(s) run, 0 failure(s)
```

Two more ways to drive it:

```
.\scripts\run-tests.ps1 -Filter httpd      # only the two httpd tests
.\scripts\run-tests.ps1 -Config Debug      # same suite, Debug build
```

The **Debug** configuration matters: MSVC's default Debug flags bring the
*debug CRT* (a heap with guard pages around every allocation — a
use-after-free *poisons* the block, so the *next* access faults instead of
*reading stale values*) and `/RTC1` (basic runtime checks). Bug #1 above
"occasionally returned a garbage PID" under Release; under Debug's
guard-paged heap it fails *deterministically*. **Run both configurations**
— Release for steady-state behavior, Debug as the *tripwire* for memory
discipline. (Both are green in this repo: that is a standing requirement,
not a coincidence.)

> **Your move.**
> 1. **The chaos test (the exercise Chapters 17 and 19 both promised).**
>    Add this to `tests/net_test.cpp`:
>    ```cpp
>    TEST(tcp_transfer_under_chaos) {
>        Booted b({ "wget http://192.168.1.2/", "exit" });
>        T_OK(b.boot() == 0);
>        b.k->cable.chaos = true;          // 20% of every frame is lost
>        b.run();
>        T_HAS(b.out(), "hello from the REMOTE HOST");
>        T_EQ((s64)b.k->live_tasks(), 0);
>    }
>    ```
>    Run it a few times (`mini-os-tests tcp_transfer_under_chaos`). It
>    will **fail** — sometimes with a *hang* (the watchdog line, no page),
>    sometimes with `wget: connect failed`. Now *diagnose*: which frames,
>    once lost, have *no recovery path*? (Follow the code: `tcp_segment`
>    arms `retx` only for `len || fin` — a **SYN** and a **SYN-ACK** are
>    never retransmitted, so a lost handshake segment hangs `connect`
>    forever, and `BLK_CONNECT` has no timeout; and the remote HTTP server
>    answers *once* (`responded` flag) — a lost *body* is never resent,
>    because by then the client's own timer has been *cancelled by the
>    ACK*. You have just found three lines of Chapter 23's "what the
>    simulation doesn't do" list *from the test side*.) Hard mode: *fix
>    it* — arm the retransmit timer for the handshake (client: a `SYN_SENT`
>    connection keeps a deadline; remote server: a repeated `SYN` in state
>    `SYN_RCVD` must *re-send the SYN-ACK*, not a bare ACK; and someone —
>    server or client — must retransmit the *response*).
> 2. **A test that can fail.** Write `TEST(netstat_after_ping)` asserting
>    `T_HAS(b.out(), "arp entries 1")` after `ping remote` — then *break
>    it on purpose* (assert `arp entries 2`), run it, and read the `FAIL`
>    line. A test that cannot fail is not a test; the *ability to be
>    wrong* is what makes the PASS mean anything.
> 3. **What does `live_tasks() == 0` *not* catch?** (A *zombie* — `live()`
>    excludes `ZOMBIE`, so a child that died but was never reaped keeps
>    the count at *zero*; that leak needs the *console* assertion (`ps`
>    lacks a `Z`), Bug #2 above. And it does not catch a *wrong-but-clean*
>    run either: a transfer that completes but *dropped 40 segments* to
>    get there still ends with `live_tasks() == 0`. The *how* needs its own
>    assertions — `T_EQ((s64)b.k->net.retrans, 0)` for "no loss was
>    needed," a `T_LACKS(b.out(), "watchdog")` for "nothing hung." **The
>    invariant says the machine *ended* right; only the counters say it
>    *got there* right.**)

Next: [Chapter 22 — Your own program](ch22-your-own-program.html).
