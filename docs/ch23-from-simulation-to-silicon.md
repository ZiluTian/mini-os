# Chapter 23 — From simulation to silicon

Chapter 1 made a deal: *we build the operating system together, from the
designer's seat, one decision at a time.* This is the last chapter, and it
is the *receiving*. Every "Design decision" callout in this book was a
fork in the road with an alternative we rejected; every "Pitfall we hit"
was a place where the machine did something we didn't expect. Now the
whole machine sits in front of you — 42 tests green, an HTTP page
travelling down a virtual cable, a shell that forks and waits and
reaps. So this chapter answers the question the deal implies: **what is
this, exactly — an OS, or a model of an OS? And what survives when the
model meets the metal?**

The honest answer has two halves. First, a *ledger*: every place where
the simulation *is not* silicon, named — because a simulation that hides
its seams teaches you to trust them. Second, the *other* list: the parts
that are not simulation at all — the *decisions* — which are exactly the
parts you can carry to a real machine unchanged.

## The ledger: where the simulation stops

**CPU and scheduling — one thread, and the preemption is *cooperative*.**
The whole OS runs in *one host thread*. A "context switch" is a
*coroutine-frame swap* in that thread (`t->co = t->exec_co; ctx_sw++;`,
Chapter 22); there is no register file to save, because there is no CPU
state to save. *Preemption* exists (the `QUANTA = 8` quantum, the
priority rings, Chapter 4) but it is enforced *between steps* — at a
`co_await` or a step boundary, by the run loop. A "program" that spins in
a tight loop *without a syscall* runs to the end of its quantum… and,
more importantly, the *tick* that would preempt it is *synthesized by the
same loop* (in test mode) or injected by a 10 ms *host timer thread* (in
demo mode — `hw_threads = true` runs a timer thread that `inject_tick()`s
every 10 ms of *wall clock*, and a keyboard thread that reads the
terminal). **On silicon:** a *timer interrupt* (the PIT, or the APIC
timer) fires *mid-instruction*, in the *middle of your loop*; preemption
is the interrupt handler *saving the register file* and running
`next_task()` on the saved stacks. *The design carries over* (a quantum,
a ready ring, a "next task" function — that is *literally* a scheduler);
*the mechanism does not exist here* (no interrupt vector, no registers,
no parallelism — "two cores" in this OS would still be one thread).
**Named consequence:** preemption granularity is the *syscall boundary*;
a user loop without a `co_await` cannot be *truly* preempted.

**The user/kernel boundary — *checked*, not *enforced*.** There is one
address space. "User memory" is a *range* (the `HEAP_LO`/`HEAP_MAX`
window, the text window, Chapter 8) that the *MMU function checks* on
every access (`mmu_touch`); a bad VA gets an *error return* (`-E_ACCES`),
not a *fault*. **On silicon:** *privilege levels* (ring 0 / ring 3) plus
*separate page tables* — the CPU *walks a different table* for user code,
and a bad access is a *hardware fault* (a page fault on a non-present
page) that the kernel's *fault handler* turns into a *signal* (SIGSEGV →
exit code 139, Chapter 13). **Named consequence:** a bug in a mini-os
"program" is a bug in *the process* — which is why the test suite
(Chapter 21) has to be *so* heavy; on silicon, the *hardware* isolates a
wild pointer from the rest of the machine. The simulation buys you
*readability*; silicon buys you *isolation*.

**Fork — a *policy*, not a *state copy*.** `do_fork` (Chapter 11) copies
the PCB, *clones* the page table, COW-marks the frames, shares the open
file descriptions — the *policy* of fork, complete. But the child's
*coroutine* is **new**: `kernel_fork_entry` (or the `setchild`-registered
entry, Chapter 22) — *not* "the parent's program, resumed one instruction
after `fork()`." The classic
```c
if (fork() == 0) child_code(); else parent_code();
```
is *not* the shape of a fork here; the shape is *register a child entry,
then fork* (`stress` does exactly that, programs.cpp). And `setchild`
takes a **host function pointer** (`std::function<TaskCo(Task*)>`) — the
kernel *cannot call user code* on a real machine (there is no "user
address space" for it to jump into), so this trick is *named* and
*un-portable*. **On silicon:** fork is a *copy of a state* — the child
*resumes the parent's code* with `fork()` returning *0 in a register*;
the copy includes the *instruction pointer*, and COW fires on the
child's first *write* as a *hardware page fault*. **The simulation's
fork is a decision you can read; silicon's fork is a copy you can't
inspect** — and the *policy* (what is shared, what is copied, when the
copy happens) is *the same* in both.

**Disk — a *buffer*, not a *device*.** The "disk" is an image *file* (or
an in-RAM image when `disk = "ram"`), and the filesystem *reads and
writes it synchronously* — a `read_data` is a `memcpy` out of a
`std::vector<u8>` (or a `fread` into one, flushed on close; the RAM
`tmpfs` has no file at all). No *device*, no *block layer*, no *I/O
queue*, no *interrupt*: a write is **complete when the function
returns**. **On silicon:** a *block device* (NVMe or AHCI), a *driver*,
a *queue* of outstanding requests, and a *completion interrupt* — the
filesystem *issues* I/O and then *blocks the caller* (the Chapter 15
block/wake machinery, Chapter 4) until the *interrupt* lands. **Named
consequence:** the simulation's filesystem is *deterministic* (no
latency, no ordering questions); a real one has *latency* and the
driver's *queue* is where "which write is first?" becomes a real
question. **The *format* survives**: Appendix C's layout (superblock,
inodes, bitmaps, DirEnts) is *bytes on a file* — the host can read it
*today* (the chapter's first exercise).

**The wire — *frames*, not *electrons*.** The `VirtualCable` has exactly
two physical properties: *1-tick latency* (transmit → next-tick flush) and
*chaos* (drop whole frames with probability `chaos_pct`, default 20%).
What it *does not* have: **bit errors** (the checksums in Chapter 17 are
exercised in the tests by *injected* flips, `bad[8] ^= 0x01`, not by
*rotten bits* on a wire), **reordering** (Chapter 19's out-of-order path
exists and is *tested*, but the cable never *causes* it), and **jitter**
(every frame costs exactly one tick). **On silicon:** a NIC with a *DMA
ring*, *variable* latency (microseconds to milliseconds, *measured*, not
*fixed*), bit errors (where the checksums *earn their keep*), and
reordering (where the receive *reorder buffer* the simulation names as
absent becomes *load-bearing*). And the *peer*: our remote host is a
*simplified* stack (it never retransmits; the Chapter 21 chaos exercise
found exactly the seams that implies). **What is *real* here:** the
*semantics* — the ARP exchange, the IP header, the ICMP echo, the UDP
datagram, and the TCP *sequence/ack arithmetic* are the *actual protocol
logic* (RFC-shape, Chapter 19); the *bytes* mostly match (the IP/ARP/
ICMP/UDP headers are wire-compatible; the **TCP header is 16 bytes, not
20** — no window field, Chapter 19 — so a mini-os TCP segment is *not*
wire-compatible with a real one, even though its state machine is).

**Time — a *counter*, not a *clock*.** A tick is 10 ms of *OS* time, and
the clock *is* `ticks × 10` (Chapter 4: `now_ms()`). In test mode the
ticks are *synthesized* (the clock only advances when something happens —
`nanosleep` is a *tick budget*, not a sleep); in demo mode a host timer
thread injects one every 10 ms of *wall* time. **On silicon:** a
*hardware* clock (the RTC) for "what time is it," and *interrupts* for
"what happens next"; `sleep` means the CPU *actually stops scheduling
you* until the timer fires. *The design carries over* (a tick quantum,
a `nanosleep` that *blocks and wakes*, a `date` that reads the clock);
*the source of the ticks* is the seam.

**Signals — a *vector*, delivered at a *boundary*.** `pending_sig` is a
`std::vector`; delivery happens at a *run-loop boundary* — captured
*before* the task is marked running, delivered *before* the resume
(the `had_sig` ordering, Chapter 4: "the effect precedes the
notification"); and a "handler" is a *kernel-registered C++ callback*
(`sc_signal`'s registry — another host function pointer, *named*, like
`setchild`). **On silicon:** a signal is an *interrupt* that switches to
a *user stack*, runs the *user's* handler, and `sigreturn`s; the kernel
*traps to user code* — which this simulation, by its one-address-space
nature, *cannot do*. *The semantics carry over* (the pending vector, the
default actions, SIGKILL's "you cannot catch this," the `-EINTR`
discipline, Chapter 13); *the delivery mechanism does not*.

**The programs — *coroutines*, and the "binaries" are *stamps*.** A
"program" is a coroutine in the kernel's process (Chapter 22's mapping
table); its "binary" is a 12-byte MPB1 header + rodata (Chapter 22),
*stamped into `/bin` at boot* from the in-memory registry — the *reverse*
of a real install (where the file is *primary* and the loader *maps it*).
**On silicon:** ELF; a loader that *maps and jumps*; no function pointer
may cross the user/kernel boundary (which is what makes `setchild` the
simulation's *one-way* trick).

That is the whole ledger: *eight seams, all named.* None of them is a
*lie* — each is a *decision with a cost*, and the cost is stated in the
chapter where the decision was made (the 2 MB kernel heap, Chapter 9; the
16-byte TCP header, Chapter 19; the no-reorder-buffer NACK, Chapter 19;
the single-threaded `httpd`, Chapter 20; the no-SYN-retransmit seam the
chaos test found, Chapter 21). A simulation that *hides* its seams
produces engineers who *trust* them; this one writes them in the
margins.

## The other list: what is *not* simulation

Now the second half — the parts of this OS that are *decisions, not
models*, and would run on a real machine *unchanged*:

- **The negative-errno convention** (Chapter 2). Linux *is* this: the
  syscall returns a *negative* errno in the *register*; the C library
  negates it into `errno`. You built the *ABI* of a real kernel.
- **"Everything is a file"** (Chapters 14, 20, 22). The `File::VOps`
  table (read/write/lseek/close) *is* the kernel's `file_operations`
  struct, down to the shape; the fd table (Chapter 5) *is* the per-process
  fd table; `dup2`'s refcounted description (Chapter 14) *is* how pipes
  and files share a *struct file*.
- **Block and wake** (Chapters 4, 6, 14, 20). A task that blocks on I/O
  and a driver that *wakes it when data arrives* (`rd_wait`, `wr_wait`,
  `wait_rd`…) — *this is the wait queue*, one waiter per queue (the
  simulation's named simplification; a real queue is a *list*, but the
  *discipline* — "block, and the device wakes you" — is *identical*).
- **Zombies and `waitpid`** (Chapter 13). The state machine, the
  "dead-but-unreaped" slot, the SIGCHLD — *POSIX semantics, verbatim*.
- **The fork/exec/dup2 order** (Chapters 16, 22). `dup2` the arranged fds
  onto 0/1, *close* the extras, *then* exec — *the exact* POSIX pipeline
  wiring, in the *exact* order.
- **COW fork *semantics*** (Chapter 10). Write-time copy, frame
  refcounts, the parent's PTE marked, the *first write* pays — the
  *policy* is the real one; only the *enforcement* moves from a C++
  check to a hardware fault.
- **The TCP state machine** (Chapter 19). The seq/ack arithmetic, the
  SYN-consumes-a-number rule, the NACK-by-re-ACK, the FIN ordering —
  *the real protocol's logic*, in a 16-byte header.
- **The shell** (Chapter 16). A *parser* that forks a *subshell per
  pipeline stage* and waits on the children — *bash does the same
  thing*; your `run_stages` is a 200-line bash.
- **Test-the-machine** (Chapter 21). The assertions are *behavioral*
  ("the console says `bytes from 192.168.1.2`"; "no task leaked"); the
  *same* suite, aimed at a QEMU-booted real kernel, would still *mean the
  same things* — which is the point of writing them against the console,
  not the internals.

One-sentence version of the split: **if it is a *decision*, it is
portable; if it is a *law*, it is silicon's.** The page *fault* is a law;
the *COW policy* is a decision. The *timer interrupt* is a law; the
*quantum and the ready rings* are decisions. This book *made the
decisions* — and that is why the machine you have is *yours* in the way
that matters: you can *argue with it*.

## The road to silicon (a map, not a second book)

If you wanted to *continue* — the same design, on metal — the path has
five steps, and each one is "replace *this* named seam with *that* law":

1. **The real MMU.** Replace the `mmu_touch` *checks* (Chapter 8) with a
   *page-fault handler*: the x86-64 PML4 walk, the CR3/CR4 bits, present/
   writable/user bits *in the PTE*. The *code that handles* a fault is
   what you keep (the demand-page allocation, the COW copy, the `-E_ACCES`
   → SIGSEGV mapping); the *walk* becomes hardware.
2. **Real preemption.** A PIT/APIC *timer interrupt* → an *interrupt
   handler* that saves the *register file*, runs `next_task()`, and
   restores. The run loop's "step" becomes a *kernel entry from the
   vector table*; `QUANTA` stays.
3. **The user/kernel split.** Ring 3; a *syscall gate* whose handler
   *is* `dispatch` (Chapter 5, the same switch); *separate page tables*
   per process (the kernel maps itself into *every* address space —
   "kernel virtual addresses"); the *exception* that turns a user #PF
   into a *signal* instead of a *crash*.
4. **The real disk.** A block driver (NVMe/AHCI); the fs *issues* I/O and
   *blocks on the completion interrupt* (the Chapter 15 block/wake, now
   wired to a device); the image file becomes a *block device*.
   **The format does not change** — Appendix C's superblock is read by
   the host tool you wrote in this chapter's exercises, *whether the disk
   is a file or a flash chip*.
5. **The real wire.** A NIC driver (the cable becomes a *ring of DMA
   descriptors*); latency becomes *variable* — and Chapter 19's named
   gaps (*the adaptive RTO, the window, the reorder buffer*) stop being
   *named* and start being *needed*; the checksums start catching *real*
   bit rot.

Each step: **the design from this book plugs in; the mechanism from this
book goes away.** That is the entire "from simulation to silicon," in
one direction.

## Run it: the machine, one last time

```
.\scripts\demo.ps1
```

and watch the whole book boot:

```
[ 0.000] mini-os booting... 32 MB RAM, 8192 frames
[ 0.001] 128 inodes, 8192 blocks formatted
[ 0.002] tmpfs mounted at /tmp, devices registered in /dev
[ 0.003] eth0 up: 192.168.1.1/24, remote host 192.168.1.2 on cable
mini-os:/$
```

`ps` (the scheduler, the zombies, the priorities); `meminfo` (the frames,
the COW-shared, the text pool, the kernel heap — Chapters 7–10 in four
numbers); `httpd 80 &` then `wget http://localhost/` (every vtable, every
state, Chapters 14–20); `ping` (the ARP table, the cable, the 20 ms
round trip); `netstat` (the counters that *proved* it all). Every line of
that demo is a chapter; every chapter is a decision you made, in order,
from the designer's seat.

> **Your move.** *(These are the book's last exercises — the last three
> things it asks of you.)*
>
> 1. **A host tool for the disk** *(the final exercise of the build).*
>    `mini-os.exe mkfs disk\probe.img` formats an image *without booting*
>    (main.cpp's `mkfs` command: `mkfs: formatted disk\probe.img
>    (8192 KB, superblock FNIM)` — the magic's bytes, little-endian). Boot once (`--script` with just
>    `exit`) so `/bin` gets stamped. Now write a *host* C++ program — on
>    your own machine, *no kernel involved* — that opens the `.img`,
>    reads block 0, checks the magic (`0x4D494E46`, little-endian),
>    prints the superblock (nblocks, ninodes, the bitmap blocks,
>    `ino_table0`, `root`), walks the *inode table* (16 × 64 B per
>    block, from `ino_table0`), and lists the *root directory* (its
>    inode's `data[0]` block, 32-byte DirEnts: `ino` + `name[28]`).
>    Appendix C is the whole spec. *You have now written a host tool for
>    your OS's filesystem — a tiny `ls` for the disk format, running on
>    the machine that "has" the disk.*
> 2. **Pick a seam and close it.** The ledger is a *to-do list*, not a
>    wall. Take Chapter 21's chaos hard-mode (the missing SYN/SYN-ACK
>    retransmission — the full spec is there), *or* make the cable
>    *reorder*: swap two frames in `VirtualCable::flush` with some
>    probability, and watch Chapter 19's out-of-order → NACK-by-re-ACK
>    path *actually fire* (today chaos only *drops*, so the `h.seq >
>    rcv_nxt` branch has never had a real cause). Either way, the lesson
>    of the ledger is *this*: **the simulation is not the destination;
>    it is the map you keep updating.**
> 3. **Translate.** For the *scheduling* row of the ledger, write one
>    sentence in the form "here, X is Y; on silicon, X is Z" (e.g.
>    "here, preemption is a quantum check between steps; on silicon,
>    preemption is a timer interrupt that saves the register file").
>    Do all eight rows. *If you cannot name the Z for any row, re-read
>    that chapter* — that row is where the abstraction stopped being
>    concrete, and it is exactly where the next build starts.

---

## The deal, kept

Thirty-odd hours ago you had a C++ compiler and no idea what a
`waitpid` was. Now you have a machine that *boots, schedules, and powers
off*; *processes* with fork/exec/wait/zombies/signals; *32 MB of memory*
with two-level page tables, demand paging, COW fork and a refcounted
text pool; a *Unix-format disk* with a VFS, a shell, and pipes; a
*network* — cable, ARP, IP, ICMP, UDP, and a TCP stack that retransmits
— with an `httpd` and a `wget` to prove it; and a *test suite* (42 tests,
three real bugs) that *proves the machine* the way only a machine can.

The book's promise was *depth from the designer's seat*: not "here is a
picture of a process table," but *here is the process table, here is why
it is shaped this way, here is the bug it had, and here is the test that
now guards it.* The receiving above is the audit of that promise — the
seams, named, and the decisions, portable.

What the book *owes* you is the *hardware*. It is a short list, and the
first item is the one with the most payoff: **the page-fault handler**
(step 1 of the road). Everything after it — the interrupt, the rings,
the driver, the wire — is the same book with *more pages and a vector
table*. You have read the design. Go write the metal.

*(When you want the machine's reference sheet on the shelf — the 47-syscall
table, every wire format byte-by-byte, and the disk format your host tool
will read — it is here: [Appendix A](appendix-a-syscalls.html) ·
[Appendix B](appendix-b-wire-formats.html) ·
[Appendix C](appendix-c-disk-format.html).)*
