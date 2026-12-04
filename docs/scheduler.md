# The scheduler

A CPU can run one thing at a time. The scheduler decides what that is on every CPU, moment to
moment, and moves threads around when one CPU has too much to do and another has nothing.

This page covers threads themselves, how a CPU picks the next one, how threads spread across a
machine, and the helpers for work that can't happen inside an interrupt. Waiting for things
(mutexes, wait queues, sleeps) has its own page, [synchronization.md](synchronization.md).

## The pieces

```text
                    Scheduler  (sched/scheduler.hpp)
             places threads on CPUs, switches between them
                              |
        +---------------------+----------------------+
        |                                            |
  one per NUMA node                             one per CPU
  NumaDomain  (numa_domain.hpp)                  RunQueue  (runqueue.hpp)
  bitmaps: who is idle,                          real-time FIFOs
  who has work to spare                          + EevdfQueue for everyone else
                                                 + the idle thread
```

There's no global lock, no global queue, and no table sized for the biggest machine imaginable.
Each CPU keeps its scheduling state in its own per-CPU area and each node keeps its state in its
own memory. What a CPU does to itself stays on its own cache lines, which is most of what makes a
scheduler fast on a big machine.

## Threads

A thread is a kernel stack plus whatever the CPU needs to pick up where it left off. The
mechanism for moving a CPU from one thread to another is `switch_to()`; deciding when to call
it, and with which thread, is the scheduler's job.

Kernel threads run kernel code only. A user thread is a kernel thread whose entry function goes
to ring 3 and never returns: it belongs to a process, runs in that process's address space, and
has a user stack there as well as its kernel stack. It comes back into the kernel only through
interrupts and system calls.

The `switch_to()` path dispatches optional CPU state hooks via `StaticCall` (`update_ring0_stack` for
TSS RSP0 vs `IA32_FRED_RSP0`, `save_user_bases` for `FSGSBASE` vs NOP, `save_user_pkru` and
`switch_pkru` for `PKU`, `switch_xfd` for `XFD`/AMX, and `clear_avx_upper` for `VZEROUPPER` on AVX),
and tracks `FS_BASE` lazily (including restoring `0` on return to a kernel thread).

Every CPU wraps the stack it booted on into a thread before it goes online. That's the CPU's
idle thread, and it means `current()` is never null after boot.

Note that `Scheduler::finish_switch()` returns whether a scheduler lock handover occurred so
threads started directly via `switch_to()` in tests don't double-decrement preemption count in
`entry_launchpad()`, and `Scheduler::enqueue()` checks `preferred_cpu` against `possible_cpus()`,
returning `InvalidState` when invalid.

### A thread's life

```text
  create_kernel() / create_user()
               |
               v
           Created --- Scheduler::enqueue() ---> Ready <--------------+
                                                   |                  |
                                                   | picked           | wake(), or a timer
                                                   v                  |
                                                Running ---------> Blocked / Sleeping
                                                   |
                                                   | entry function returns
                                                   v
                                                  Dead --- kreaperd ---> destroyed
```

A new thread doesn't run until it's handed to `Scheduler::enqueue()`. After that the scheduler
owns it, and it goes away on its own when it's done, so don't keep the pointer around.

When the entry function returns, the thread turns `Dead`, runs its exit hook if it has one, and
leaves the CPU for good. It can't free its own stack while standing on it, so `kreaperd`
destroys it later (see "Cleaning up dead threads" below).

A user thread can only be stopped from outside, with `Scheduler::request_exit()`. It notices on
its next way back to ring 3, in `Scheduler::return_to_user()`. That's the one point where a user
thread holds no locks and has nothing half done, and every interrupt that takes it into the
kernel passes through there on the way out.

### Stacks

Kernel stacks are 32 KiB by default and at least 16 KiB. Each one has a random canary in its
lowest word and an unmapped gap below it, so running off the end faults, or at worst gets caught
at the next switch. `switch_to()` checks the canary and the stack pointer even in Release builds:
two loads is cheap compared with letting a corrupted thread run wherever its stack sends it.

Stacks of the default size aren't unmapped when their thread dies. Up to 32 of them wait for the
next threads, so creating a thread usually maps nothing and shoots down no TLBs. Under memory
pressure the shrinker gives them back (`Thread::stack_cache_stats()` shows how well this works).

### The FPU is opt-in

The kernel is compiled to stay away from FPU, SSE and AVX registers, so most threads never need
a save area for them. A thread gets one only if it asks, or if it uses the FPU inside a
`utils::FpuGuard`. User threads always have one, because their registers belong to the user and
must survive whatever the kernel does in between. AMX tile data is a further opt-in on top of
that, since it costs 8 KiB per thread.

```cpp
utils::QSpinlock lock;  // whatever protects the data the section works on

{
  utils::FpuGuard guard{lock};
  asm volatile("movq %%rax, %%xmm0" ::: "memory");
}
```

Sections can nest, and only thread context can use them: an interrupt handler would have no
way of knowing whose registers it was about to overwrite. For a kernel thread, what one section
leaves in the registers stays across sections (`begin_kernel_fpu()` only sanitizes FPU state when
saving a user thread's context). A user thread's registers are saved at the start and come back at
the end.

## How a CPU picks the next thread

Each CPU's run queue has two tiers.

| Tier | Who | How it shares |
|---|---|---|
| Real-time | `RealTime` and `TestRunner` threads, one FIFO per level | It doesn't. A real-time thread runs until it blocks, yields to an equal, or loses the CPU to a higher level. A `RealTime` one also gives way to fair threads once it has used its budget (below). |
| Fair | everyone else | EEVDF, below. |

The idle thread is on neither tier. It runs when both are empty.

### Keeping real-time threads in check

A `RealTime` thread that spins would starve every fair thread on its CPU, daemons included. So, as
in Linux, `RealTime` threads get 950 ms of every second while fair threads wait. Once a CPU's
`RealTime` threads have used that, they rank below its fair threads until the period ends.

- With nothing fair to run, they keep the CPU: no time is wasted idling.
- The run queue charges `RealTime` time in `update_clock_locked()`, like fair time, and starts a
  new period once the old one is over.
- The slice timer goes off when the budget runs out while fair threads wait, and at the end of
  the period while `RealTime` threads are held back. The CPU is tickless, so without those two
  nothing would ever interrupt a spinning thread to look.
- `TestRunner` is the kernel's own and goes unchecked.

### The lock covers a context switch

When a CPU switches threads, it takes its run-queue lock on the old thread and releases it on the
new one, in `Scheduler::finish_switch()`. Whoever holds a queue's lock therefore never sees
anything half done: a thread on the queue has fully left its CPU, and the current thread really
is the one running. Without this, another CPU could start a thread that's still saving its
registers on the very stack it's about to be started on.

No code ever holds two run-queue locks at once. Moving a thread means taking it off one queue,
dropping that lock, and then putting it on the other. With only one lock at a time there's no
lock order to get wrong.

## Fair sharing with EEVDF

Ordinary threads share a CPU using EEVDF (Earliest Eligible Virtual Deadline First, from Stoica
and Abdel-Wahab, 1995). The idea is simple once the words are out of the way. For every thread,
ask two questions:

1. Has it received less than its fair share of CPU so far?
2. Of the threads for which the answer is yes, whose turn is due first?

Run that one. The bookkeeping behind those questions:

- Each thread has a weight. A normal thread weighs 1024, and twice the weight means twice the
  share.
- Its virtual runtime is the CPU time it has received, scaled down by its weight. A heavier
  thread's virtual runtime grows more slowly, so equal virtual runtimes mean everyone got what
  their weight says they should.
- The queue's virtual time is the weighted average of everyone's virtual runtime. A thread whose
  virtual runtime is at or below it is owed time, and is eligible. How far below is its lag.
- Each thread also has a virtual deadline: its virtual runtime plus one slice. A shorter slice
  means an earlier deadline, so the slice is how a thread trades throughput for latency. It has
  nothing to do with the size of its share.

Lag is what keeps this honest across sleeps. A thread that leaves the queue keeps its lag and
comes back with it, so blocking doesn't wipe out a debt, and being away doesn't earn anything.
At most two slices of lag go with it, either way.

| Setting | Value | Why |
|---|---|---|
| Default slice | 2 ms | How long a thread runs before its deadline moves on. |
| Shortest slice | 0.25 ms | Anything shorter spends more time switching than running. |

The queue is an AVL tree sorted by deadline, where every node also remembers the lowest virtual
runtime in its subtree. That single number answers "is anything down there eligible?" without
looking, so finding the earliest eligible deadline takes one walk from root to leaf. The tree
nodes live inside the threads themselves. A scheduler that has to allocate can run out of memory
while waking a thread, and there's nothing sensible to do then, so queueing here can't fail.

`EevdfQueue` is pure arithmetic on that tree, with no locks, clocks or threads involved. It runs
on fake time just as well, which is how the tests exercise it.

## Where a thread goes when it wakes

A thread that becomes runnable goes to the first of these that works out:

1. The CPU it last ran on, if that CPU is idle. Its cache might still be warm.
2. An idle CPU sharing a last-level cache with that one, preferably a whole idle core: a thread
   next to a busy hyperthread sibling gets a lot less done.
3. An idle core on its home node, then any idle CPU there.
4. Idle CPUs on other nodes, nearest first.
5. The less busy of two random CPUs on its home node. Two random samples are nearly as good as
   asking everyone, for a fraction of the cache misses.

Most of this is a single atomic operation on a bitmap in the node's `NumaDomain`, and taking the
bit also claims the CPU. Two threads waking at the same moment therefore don't pile onto the same
idle CPU.

### Why CPUs are ranked this way

Moving a thread costs more the less the two CPUs share. Between hyperthread siblings nothing is
lost. Within a cluster, the L1 cache goes. Within a shared last-level cache, the L2 goes too, but
the data is still a few nanoseconds away. Beyond that the thread starts cold, and on another
node it leaves its memory behind.

To find "nearby" quickly, each CPU gets a slot in its node, in APIC ID order. APIC IDs are laid
out from the package down to the hyperthread, so every core, cluster, cache and package becomes
a contiguous range of slots. Looking for an idle CPU nearby is a masked look at a few words of a
bitmap, and widening the search is widening the range. No domain structures to walk.

On hybrid machines, CPUs don't all get the same work done. Each has a capacity (1024 for the
fastest) that decides which of several idle CPUs gets a thread, and evens out load comparisons:
three threads on a half-speed CPU are worse off than five on a full one. CPUID doesn't say how a
small core compares to a big one, so the kernel assumes 60%. That figure only has to get the
order right.

None of this ever moves a running thread. It only decides where threads should go next.

### Handing the CPU to an IPC partner

A call to a server, and the server's answer, are the commonest wakeups there are. Each time, the
thread doing the waking is about to block on the thread it wakes. Placing the woken thread on
another, idle CPU would cost an IPI and a cold cache, while the waker's CPU is about to be free.

So such a wakeup is *sync* (`Scheduler::wake(thread, true)`):

- the woken thread comes to the waker's CPU, unless it's pinned elsewhere or wants another NUMA
  node;
- the run queue remembers it as the one to pick next (`m_next_hint`), and the next pick takes it,
  if the waker did block and EEVDF counts it as eligible, so fairness to everyone else holds;
- thieves leave it alone meanwhile.

The hint is good for one pick only, and is cleared as soon as its thread leaves the queue, so it
never points at a thread that isn't there.

### The direct switch

IPC goes one step further when the partner was last on the waker's CPU, which it is from the
second round trip on: it doesn't wake the partner at all, it hands it the CPU
(`Scheduler::hand_over_to()`). The waker publishes the result (`Done`) without a wakeup, keeps the
partner's thread retained, and blocks. Then, under one run-queue lock:

1. the partner is unblocked, as a wakeup would do it;
2. the waker leaves EEVDF's books, as a block does;
3. the partner is placed exactly as `enqueue()` would place it, lag and all, and if EEVDF counts it
   as eligible it becomes the running thread on the spot (`EevdfQueue::enqueue_as_current()`),
   without going into the tree and straight out again;
4. the CPU switches to it.

If it isn't eligible, or a RealTime thread is due, it's enqueued like any woken thread and the
queue picks, still under the same lock. When the partner was last on another CPU, or isn't blocked
any more (an exit request woke it), the waker wakes it with a sync wakeup as above.

The partner's thread is let go of before the switch: the waker may stay blocked for a long time,
and a partner that runs, ends, and is reaped must not wait for it (`Thread::destroy()` spins until
nothing retains the thread). And whatever path the waker takes instead of blocking (an exit
request, a notification, a message that came in meanwhile), the partner is woken there, once.

What it doesn't skip is the system call itself: the call still comes through the usual dispatcher
and copies the message the usual way. seL4's fast path, in assembly, skips those too, and returns
the partner straight to user mode. That only works because a seL4 thread blocked in IPC has no
kernel stack of its own. Here it waits inside `wait_done()` on its own stack, which is where exit
requests, bound notifications and giving up are handled, so the partner has to come back up its
own path.

Nor would skipping them pay, as measured in Release under KVM on 2026-11-24:

| What | Time |
|---|---|
| a system call that does nothing much, entry, dispatcher and exit | 40 ns |
| an IPC round trip between kernel threads (no system call, no FPU state saved) | 0.23 to 0.24 µs |
| an IPC round trip between user threads | 0.65 µs |

The dispatcher and the copy of a message that fits in registers are a few nanoseconds of each
direction's 0.33 µs. Most of the difference between user and kernel threads is the user state
`switch_to()` saves and loads on every switch: XSAVES and XRSTORS of the FPU, the FS base, PKRU and
the kernel stack in the TSS.

IPC uses this for a call that finds its server waiting, and for a server's reply-and-receive when
no other caller is queued. With callers queued, the server carries on with the next one, and the
caller it answered is woken to go elsewhere.

Round trips, call and answer, in Release under KVM:

| | 1 CPU | 4 CPUs |
|---|---|---|
| no sync wakeup (before 2026-11-23) | about 0.8 µs | about 4.7 µs |
| sync wakeup and hint | 0.8 to 0.9 µs | 1.4 to 2.2 µs |
| direct switch | 0.63 to 0.68 µs | 0.66 to 0.70 µs |

## Spreading the work

A CPU that runs out of work steals before it sleeps: first from the CPUs it shares the most
with, then further out. It steals from another node only if the victim has threads to spare, or
has one stuck behind a real-time thread, because moving away from a thread's memory isn't free.
Each node keeps a bitmap of the CPUs with something to give, so an idle CPU checks a bitmap
instead of walking every run queue.

A sleeping CPU can't notice anything, so after every switch and every tick, a CPU that has a
thread waiting wakes an idle one to come and take it (`offer_spare_work()`). That's the only
balancing there is. A busy CPU never has to go through anyone else's queue.

The bitmaps are hints, read and written without locks. A stale bit costs at worst a slightly
worse CPU or a sleep that could have been skipped. Whoever acts on a bit takes the run-queue lock
and checks the real state, so a thread can never get lost this way.

## Preemption

While threads are waiting for a CPU, a one-shot slice timer runs on it. Each tick charges the
running thread, and at the end of the interrupt the thread loses the CPU if something else
should have it. A CPU with only one thread arms no timer at all, and an idle CPU has nothing
going off unless a thread asked for it.

Interrupts don't switch threads while the preemption count is up, so a lock taken with one of the
usual guards stays held by a running thread. The switch happens the moment the guard lets go
instead of waiting for the next interrupt.

Idle threads are never preempted. Their loop checks the queue by itself, and while the kernel is
booting (or running the test kernel's tests) they run ordinary code. When `Scheduler::preempt()`
finds a reschedule request on an idle thread, it simply clears it. Until 2026-11-15 the request
stayed up, and every preemption point and interrupt took the slow path for nothing.

## Blocking

A wakeup can arrive at any moment, or for an unrelated reason, so a wait always looks like this:

```cpp
while (true) {
  add_to_wait_list(thread);  // a waker can find it from here on
  Scheduler::prepare_to_block();
  if (condition_is_met()) {
    Scheduler::cancel_block();
    break;
  }

  Scheduler::schedule();
}
```

Nothing outside the scheduler should write this loop. `WaitQueue` wraps it, and `Mutex`,
`Semaphore`, `CondVar`, `Completion` and `sleep_for()` are built on that. See
[synchronization.md](synchronization.md).

Waking happens outside the waiter's lock, through a `WakeList`. What a woken thread usually
wants first is the lock its waker holds, and waking takes a run-queue lock and often an IPI, so
the waker lets go of its own lock before waking anyone.

## Priority

The class a thread is in decides which tier it competes in, and the weight decides its share
within that tier.

| Class | Weight | Meant for |
|---|---|---|
| `Idle` | 1 | The per-CPU idle thread |
| `Background` | 256 | Maintenance work such as compaction and reclaim daemons |
| `Normal` | 1024 | Ordinary kernel and user threads |
| `High` | 4096 | Latency-sensitive kernel workers |
| `RealTime` | 32768 | Threads that should run as soon as they can |
| `TestRunner` | 65536 | The in-kernel test runner |

A thread holding a `Mutex` that a more important thread waits for competes at that thread's
priority until it lets go (priority inheritance). `Scheduler::apply_priority()` handles the
moving around, wherever the thread happens to be: running on another CPU, or waiting on its
queue.

## Work that can't happen in an interrupt

An interrupt handler runs with interrupts off, and everything it does delays everyone else's
interrupts. The kernel offers two ways to push work out of it.

| | Deferred call (`Dpc`) | Work item (`WorkItem`) |
|---|---|---|
| Runs | on the same CPU, as the interrupt ends | in a `kworker` thread, on the same node |
| May sleep, take a `Mutex`, allocate | no | yes |
| Cost | almost nothing | a wakeup and a context switch |
| Queued twice before it runs | runs once | runs once |

### Deferred calls

```cpp
InterruptStatus on_interrupt(const Event&, void* device) noexcept {
  acknowledge(device);
  return InterruptStatus::ScheduleDPC;
}

void process_completions(void* device) noexcept { ... }

constinit InterruptRegistration g_handler{&on_interrupt, &g_device, &process_completions};
```

A deferred call runs on the way out of an interrupt, or out of a section with preemption off, as
long as nothing else is in the way: not inside another interrupt or deferred call, and not with
preemption off. That last condition is what makes it easy to use. A deferred call only ever
interrupts code that could have lost the CPU at that point anyway, so a lock held with
preemption off is already safe from it.

Why not a queue of function pointers? A queue has a size, and a full one has nothing good to do
with a call it can't take: the device has already been told everything is fine. A `Dpc` is an
object owned by whoever queues it, so queueing is one link and one flag and can never fail.

### Work queues

```cpp
void write_back(void* buffer) noexcept { ... takes a Mutex, allocates, waits for the disk ... }

constinit sched::WorkItem g_write_back{&write_back, &g_buffer};

// From anywhere, an interrupt handler included:
(void)sched::workqueue::queue(g_write_back);
```

Every NUMA node has a pool of `kworker` threads. A pool starts with one worker and grows as items
block: a worker that takes an item makes sure someone is left for the next one, starting another
worker if needed. So an item that waits on one queued after it still gets its turn. Idle workers
go away again after a while, all but the first.

An item never runs twice at the same time in one pool, and an item queued while it runs will run
again afterwards. The callback may free its own item, as long as nothing queues it again.

### Cleaning up dead threads

A dead thread can't free its own stack, and the CPU that just switched away from it is in the
middle of a context switch, which is no place for unmapping memory and waiting on TLB
shootdowns. So `finish_switch()` hands dead threads to `kreaperd`, a background thread, after
the run-queue lock is gone. From that moment nothing is standing on the dead thread's stack.

## Things that bite

- A thread's `cpu_id` changes only under the lock of the queue it currently belongs to. That's
  what makes "lock the queue `cpu_id()` names, then check again" reliable. Before this rule, one
  thread once ran on five CPUs at once.
- `Thread::try_unblock()` is one compare-and-swap. Reading the state and then writing it lets a
  running thread finish and die in between, and the write brings it back to life.
- `Thread::retain()` keeps a thread's memory alive past its lock, and `Thread::destroy()` waits
  for it. Don't hold a retain across a preemption.
- `Thread::destroy()` needs the thread to be off its stack for good. `Dead` alone doesn't mean
  that: the thread is still on its stack while its exit hook runs.
- `Scheduler::schedule()` may return on another CPU. Per-CPU pointers taken before the call are
  stale after it.
- A thread nobody gave to the scheduler is left alone by it. You can drive such a thread with
  `switch_to()` yourself, but then you also switch away from it in its exit hook and destroy it
  by hand. Don't mix the two on one thread.
- Asking another thread to exit goes through `Scheduler::request_exit()`, which also sends a
  reschedule IPI. The flag alone once left a thread spinning in ring 3 forever on a CPU with
  nothing else to run, since no slice timer was armed there.

## Where to find it

| File | What's in it |
|---|---|
| `kernel/include/sched/thread.hpp` | `Thread`, `switch_to()`, creation options, states |
| `kernel/include/sched/scheduler.hpp` | `Scheduler`, `WakeList` |
| `kernel/include/sched/runqueue.hpp` | One CPU's queue: real-time FIFOs and the fair tier |
| `kernel/include/sched/eevdf.hpp` | `EevdfQueue` and `Entity`: the fair-share arithmetic |
| `kernel/include/sched/balance.hpp` | CPU capacity, sharing groups, choosing and stealing |
| `kernel/include/sched/numa_domain.hpp` | Per-node bitmaps of idle and overloaded CPUs |
| `kernel/include/sched/priority.hpp` | Priority classes and weights |
| `kernel/include/sched/fpu_guard.hpp` | `utils::FpuGuard` for kernel FPU use |
| `kernel/include/sched/dpc.hpp` | Deferred calls |
| `kernel/include/sched/workqueue.hpp` | Work items and `kworker` pools |
| `kernel/include/sched/reaper.hpp` | `kreaperd` |
