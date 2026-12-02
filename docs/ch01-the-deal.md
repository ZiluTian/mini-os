# Chapter 1 — The deal

## What an operating system actually does

Ignore the mystique. An operating system is a program whose job is to be a
**middleman between other programs and the machine**. Every other program on
the computer — your shell, your browser, the `ping` you run — wants to do
four things, and none of them can do it alone:

1. **run on the CPU** — but there is only one (well, a few) CPU, and
   several programs want it at once;
2. **use memory** — but it is shared, and program A must not be able to
   stomp on program B's variables;
3. **store data** — but the disk is a dumb sequence of blocks, and you want
   *files* with names;
4. **talk to things** — the keyboard, the screen, the network — but those
   devices have their own weird protocols and interrupts.

So the kernel sits in the middle, and every "real" program runs as a *client*
of the kernel: it makes a **syscall** (`read`, `write`, `open`, `fork`,
`send`…), and the kernel does the actual work. An OS is, at bottom, a
concurrency engine (who runs when), a resource manager (who owns what), and
a device manager (how the bits move).

## The question: how do you learn to build one?

You have three options, and each has a price.

**Option A: read a textbook.** Cheap, safe, and you can never quite shake the
feeling that you know *about* OSes rather than *how to build* them. The
hardest 90% of an OS — the interactions, the races, the off-by-one in the
allocator — never appears in a figure.

**Option B: write a kernel on real hardware.** The classic path: boot
sequence in assembly, set up the GDT, write the first `printf` by poking
port `0x3F8`. It is magnificent, and it eats four to six weeks before you
have a blinking cursor, at which point you discover that *that* was the easy
part — the OS proper is still ahead of you, and every bug now costs a
machine reboot.

**Option C: build the OS inside a program.** This is the deal this book makes
with you: **we write an operating system, complete and working, as a C++
program that runs on the machine you are sitting at.** The host provides
nothing but a thread runtime and a terminal. Everything else — the CPU
schedule, the memory, the disk, the network — is *ours*, built in `src/`
over the next chapters.

Option C has a price: you are simulating, not running on silicon. We will
pay that debt honestly in [Chapter 23](ch23-from-simulation-to-silicon.html) —
what the simulation fakes, and what it is genuinely faithful to. (Spoiler:
the *concurrency structure* — who runs, when, in what order — is exactly
what it says it is. That is the part that matters most for understanding an
OS.)

## The trick: processes are coroutines

Here is the load-bearing design decision of the whole project, and you need
it before you write a line of kernel code.

On real hardware, a **process** is a thing the *hardware* schedules: the
CPU trap-switches between its register files and memory. In our program,
there is no second CPU to switch to. So we need a different substrate for
"program that is running, can be paused, and can be resumed later with a
result."

C++20 gives you exactly that substrate: **coroutines**. A coroutine is a
function that can pause itself in the middle of its body, remember every
local variable and exactly where it paused, and be resumed later from
wherever it was suspended. The pause point and its remembered variables are
the OS-process equivalent of the CPU state.

Now notice what the two halves of an OS look like if "processes are
coroutines":

- **User code** is a coroutine. It runs until it reaches a `co_await` on a
  syscall (`co_await os::write(me, 1, buf, n)`), and then — crucially — it
  *stops*, hands control to the kernel, and waits.
- **The kernel** is the only thing that ever resumes a coroutine. The kernel
  is a plain `for(;;)` loop in a host thread: it picks the next process,
  resumes it a little way, services any syscall, handles any interrupt,
  picks the next process, and so on.

That inverts the usual picture. In a real OS the kernel *gets interrupted*
by the hardware on behalf of a process. Here the kernel is the *driver*:
**the kernel is the only entity that ever resumes a process.** Every context
switch is a line of kernel code that says "resume that coroutine now."

This is not a cosmetic trick. It buys us:

- **no assembly** — the "trap into kernel mode" is a `co_await`;
- **a single-threaded kernel** — because the kernel is the only driver,
  kernel data structures (task table, ready queues, page tables) never need
  locks. This removes the entire multiprocessor race-condition literature
  from the build, which is a huge gift to an undergraduate;
- **total determinism in tests** — the tests do not use a real-time timer at
  all; they *synthesize* ticks, so the same test input always produces the
  same console output.

The cost — one, and real: a running coroutine cannot be preempted mid-statement
the way a running CPU can. Our scheduler works in *kernel entries*: a process
runs from one `co_await` to the next, and the kernel can only switch at
those points. We design around that (Chapter 4), and it turns out to be
enough.

> **Design decision.** Process = coroutine, kernel = the only resumer.
> Alternatives considered: a pool of host threads, one per OS process (easy
> to write, but then the "kernel" is just the C++ runtime, you have to
> reintroduce locks everywhere, and preemption is the host's decision, not
> yours — the whole point is lost); a hand-rolled context switch with
> explicit stacks (what a real unorthodox kernel would do — but that is the
> assembly tax of Option B). Coroutines are the C++20 feature whose purpose
> is literally "function state you can suspend and resume," so the
> coincidence of fit is too good to refuse.

## One clock, one tick

An OS needs a clock. Ours: **100 ticks per second; one tick = 10 ms of OS
time.** The kernel keeps a counter `tick_` that starts at 0 at boot. In
interactive mode a host thread injects a tick every 10 ms of wall clock
(Chapter 4); in tests the run loop synthesizes ticks itself. Everything
time-dependent in the OS — `sleep`, ping timeouts, ARP expiry, TCP
retransmission — is measured in ticks, which is why a `sleep 100` in a test
finishes in microseconds of host time but reads as "1 second" on the OS
clock. The OS has *no host clock of its own*; `date` and `uname` report the
simulated one.

## Your first kernel

Let us make the machine exist. Create the repository layout:

```
mini-os/
  CMakeLists.txt
  src/          the OS (you will grow this)
  tests/        the test suite (Chapter 21)
  scripts/      demo + test runners
```

`CMakeLists.txt` builds the OS (and, from Chapter 21 on, its test suite)
from the same sources — on Windows or Linux:

```cmake
cmake_minimum_required(VERSION 3.20)
project(mini-os CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
  add_compile_options(/W4 /permissive- /EHsc /utf-8)
else()
  add_compile_options(-Wall -Wextra)
endif()

file(GLOB CORE_SRC CONFIGURE_DEPENDS src/*.cpp)
list(FILTER CORE_SRC EXCLUDE REGEX "src/main\\.cpp$")

add_executable(mini-os src/main.cpp ${CORE_SRC})
target_include_directories(mini-os PRIVATE src)
```

(`CORE_SRC` is everything in `src/` except `main.cpp`. The repo's full
file also builds `mini-os-tests` — Chapter 21 adds that target, with the
`tests/` directory, to the same sources.)

The first `Kernel` can do almost nothing, and we want to see it do it
cleanly: print a banner, announce it is up, power off. A skeleton like
this needs almost no options — but one earns its keep today: `quiet`.
Your first exercise (at the end of this chapter) runs the binary with
and without it, and the test suite (Chapter 21) will need it too — a
test that asserts on the console does not want a banner in the middle of
its expected output. So `Options` starts with exactly one field, in
`src/kernel.h`:

```cpp
// kernel.h - the Kernel
#pragma once

class Kernel {
public:
    struct Options {
        bool quiet = false;          // suppress the banner
    };

    explicit Kernel(Options opt);
    int  boot();        // 0 on success
    void run();         // main loop until halt
    void halt();        // request power-off
    void kprint(const char* fmt, ...);

    Options opt;        // the boot options, as passed by main()

private:
    bool halted_ = false;           // set by halt(); the run loop checks it
};
```

> **C++ note.** Two language habits in that block. `#pragma once` tells the
> compiler "count this header at most once per file": without it, two
> headers that both include `kernel.h` would declare `class Kernel` twice,
> and the compiler would reject the second. And the header/implementation
> split: `kernel.h` holds the *declarations* (names, types, signatures —
> what the class looks like), `kernel.cpp` holds the *definitions* (bodies
> — what the methods do). Each `.cpp` compiles on its own; the linker joins
> declarations to definitions. And the `explicit` on the constructor: it
> forbids the compiler from *implicitly* building a `Kernel` out of an
> `Options` wherever it feels one is wanted — you must write
> `Kernel k(opt);` out in the open.

And here is the rule for the rest of the book: **the struct grows, and a
field arrives only in the chapter that needs it.** When the run loop
arrives (Chapter 4), the struct gains the driver knobs — `hw_threads`,
`max_ticks`, the output `sink`, and the two scripted-input fields. When
the filesystem arrives (Chapter 15), it gains `disk_path`, the address of
the host file that is the OS's disk. By the end the struct has seven
fields, every one of them earned in the chapter where its reason becomes
obvious; the `src/kernel.h` you read at the end of the book is this
skeleton's struct with those arrivals appended.

And the first, almost embarrassing `src/kernel.cpp` — a `boot`/`run` pair,
plus the constructor, `halt`, and a `kprint` that will outlive the whole
build:

```cpp
// kernel.cpp - the Kernel: for now, a banner and a power-off
#include "kernel.h"
#include <cstdarg>
#include <cstdio>
#include <utility>

static const char* BANNER =
"      .===============================.\n"
"      |        M I N I - O S          |\n"
"      |  C++20 kernel, 100 Hz tick    |\n"
"      '==============================='\n";

Kernel::Kernel(Options o) : opt(std::move(o)) {}

int Kernel::boot() {
    if (!opt.quiet) kprint(BANNER);
    kprint("[ 0.000] mini-os 1.0 (c++20/x64) booting...\n");
    kprint("[ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.\n");
    return 0;
}

void Kernel::run() {
    // (nothing to schedule yet; just power off)
    kprint("\n[ shutdown ] 0 process(es) still alive at power-off, memory: 0 MB used\n");
    kprint("bye.\n");
}

void Kernel::halt() {
    halted_ = true;
}

void Kernel::kprint(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) {
        std::fwrite(buf, 1, (size_t)n, stdout);
        std::fflush(stdout);
    }
}
```

One function in there earns its keep: `kprint` is the kernel's *only*
printing function — every byte the OS will ever print funnels through it.
Today it writes straight to `stdout`; when the output `sink` arrives
(Chapter 4), that body ends at `sink->write` instead, and nothing else in
the kernel has to change.

> **C++ note.** The `...` in `kprint` is C's *variadic argument* — "a
> format string, then any number of arguments of any type", the same deal
> as `printf`. The compiler does not pass them as ordinary parameters; the
> `va_list ap; va_start(ap, fmt); ... va_end(ap);` block is the machinery
> for walking them one at a time in the order they were passed, and
> `std::vsnprintf` (the `v` is for variadic) is the `snprintf` that
> consumes them. Read the constructor the same way: `Kernel::Kernel(Options
> o) : opt(std::move(o)) {}` — the `: opt(...)` clause is a *member
> initializer list*, which initializes members from the argument **before**
> the body `{}` runs; and `std::move(o)` says "o is going out of scope
> anyway — take what it holds instead of copying it". You will see
> `std::move` all over this book; it is how C++ transfers ownership cheaply.

The host entry point, `src/main.cpp`, turns arguments into an `Options`,
then boots:

```cpp
// main.cpp - host entry point
#include "kernel.h"
#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    Kernel::Options opt;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--quiet") opt.quiet = true;
        else {
            std::printf("mini-os: unknown option '%s'\n", a.c_str());
            std::printf("usage: mini-os [--quiet]\n");
            return 1;
        }
    }
    Kernel k(opt);
    if (k.boot() != 0) return 1;
    k.run();
    return 0;
}
```

(Later chapters earn the other flags — `--disk`, `--script`, `--ticks` —
one new branch in that loop each; the loop shape never changes.)

> **Run it.** Build it with the generator your platform has, then run the
> binary it produces:
>
> *Windows (Visual Studio generator):*
>
> ```bat
> cmake -B build -G "Visual Studio 17 2022" -A x64
> cmake --build build --config Release -- /m
> build\Release\mini-os.exe
> ```
>
> *Ubuntu (Unix Makefiles generator):*
>
> ```
> cmake -B build -G "Unix Makefiles"
> cmake --build build
> ./build/mini-os
> ```
>
> Both print the same thing:
> ```
>       .===============================.
>       |        M I N I - O S          |
>       |  C++20 kernel, 100 Hz tick    |
>       '==============================='
> [ 0.000] mini-os 1.0 (c++20/x64) booting...
> [ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.
>
> [ shutdown ] 0 process(es) still alive at power-off, memory: 0 MB used
> bye.
> ```

An operating system that boots and powers off. It is a `Kernel` object with
a banner, and it is not a joke: from this skeleton, every subsequent chapter
adds one subsystem and never tears anything out. The final OS is this `boot`
with the subsystems filled in:

```
[ 0.000] mini-os 1.0 (c++20/x64) booting...
[ 0.000] physical memory: 8192 frames x 4096 B = 32 MB
[ 0.001] mounted root filesystem (disk\demo.img)
[ 0.002] tmpfs mounted at /tmp, devices registered in /dev
[ 0.003] eth0 up: 192.168.1.1/24, remote host 192.168.1.2 on cable
[ 0.004] starting init: /bin/sh (pid 1)
[ 0.005] all subsystems up. welcome to mini-os. type 'help' for commands.
mini-os shell ready (type 'help' for commands)
mini-os:/$
```

That final line — `mini-os:/$` — is where this book is heading.

## The map of the build

- **Chapters 2–6** make the machine real: the address-space geometry, the
  process control block, the kernel run loop, the syscall trap, and a console
  you can actually talk to. After Chapter 6 you can type a command and a
  program can answer it.
- **Chapters 7–10** build memory: the frame pool, the page tables, the
  kernel heap, and copy-on-write fork.
- **Chapters 11–13** build processes: `fork`, `exec`, `waitpid`, zombies,
  and signals.
- **Chapters 14–16** build I/O: the virtual filesystem, a real Unix-style
  disk format, and the shell.
- **Chapters 17–20** build networking: ethernet, ARP, IP, ICMP, UDP, TCP,
  and an HTTP round-trip over a virtual cable.
- **Chapters 21–23** close the loop: the test suite (and the three real bugs
  it caught), writing your own program, and the honest accounting of what a
  simulation is and is not.

> **Your move.** Before we go on, run the binary with `--quiet` and without
> it, and with a bogus option (it is rejected — `main` parses only the
> flags that exist so far). Note how `main` turns arguments into
> `Kernel::Options`, and keep the rule in mind: the struct will *grow* as
> the build does — Chapter 4 adds the driver knobs, Chapter 15 the disk —
> and every field arrives with its reason.

Next: [Chapter 2 — Design the machine](ch02-the-machine.html).
