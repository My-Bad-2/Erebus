# Waiting and locking

Two threads touching the same data at the same time is how kernels corrupt themselves. This page
is about the tools that stop that, and about the ones that let a thread wait for something to
happen without burning a CPU.

They split into three families:

| You want to... | Use | Can sleep while holding? | Usable in an interrupt handler? |
|---|---|---|---|
| Protect a few instructions | a spinlock (`QSpinlock`, `TicketSpinlock`, `RWLock`) | no | yes, with interrupts off |
| Protect longer work that may sleep | `sched::Mutex` | yes | no |
| Wait for something to happen | `WaitQueue`, `Semaphore`, `CondVar`, `Completion`, `sleep_for()` | it *is* sleeping | only to wake others |
| Read shared data with no lock at all | RCU (`rcu::ReadGuard`) | no | yes |
| ...and the reader needs to sleep | sleepable RCU (`rcu::SleepableDomain`) | yes | no |

## Spinlocks

A spinlock makes the waiting CPU loop until the lock is free. That's the right trade when the
critical section is a handful of instructions: going to sleep and waking up again would cost far
more than the wait. The kernel has three.

`QSpinlock` is the default. It follows Linux's queued spinlock, in the layout Linux uses for very
large machines. Uncontended, taking and releasing it is a single atomic operation each. The first
waiter spins on the lock word itself. Everyone after that joins a queue and spins on a slot of its
own, so a crowd of waiting CPUs doesn't bounce the lock's cache line between them. Waiting is
first come, first served.

```text
  lock word (32 bits)
  +------------------+-----------+---------+-----------------+
  | owner CPU + 1    | node idx  | pending | locked byte     |
  | bits 11-31       | bits 9-10 | bit 8   | bits 0-7        |
  +------------------+-----------+---------+-----------------+
        tail of the waiting queue
```

Each CPU has 4 queue slots, one per context that might be waiting at the same time (ordinary code,
deferred calls, interrupts, NMIs). A slot is only busy while its CPU waits, never while it holds a
lock, so holding many locks at once costs nothing extra.

`TicketSpinlock` is the simple fair lock: take a number, wait until it's called. Waiting behind the
owner dispatches through `wait_monitor` (`StaticCall`: `UMONITOR`/`UMWAIT` on `WAITPKG`,
`MONITORX`/`MWAITX` on `MONITORX`, or `PAUSE` on the `x86-64-v2` baseline), and waiters further
back in line scale their delay through `wait_time` (`TPAUSE` on `WAITPKG` or a bounded `PAUSE`
loop on `x86-64-v2`).

`RWLock` lets many readers in at once, or one writer. It prefers writers: once a writer is waiting,
new readers back off, so a steady stream of readers can't starve writers. The catch is that a CPU
holding the read lock must not take it again, because it might end up waiting for a writer that
waits for it.

### Guards

Locks are taken through guards from `utils/locks/guards.hpp`, which also handle preemption and
interrupts for you.

| Guard | Disables | Use it for |
|---|---|---|
| `PreemptGuard` | preemption | data only threads touch |
| `IrqSaveGuard` | preemption and interrupts | data an interrupt handler also touches |
| `NakedGuard` | nothing | `sched::Mutex`, which manages that itself |
| `Shared*` / `Exclusive*` variants | as above | reader and writer sides of an `RWLock` |

Every guard re-enables interrupts before it re-enables preemption. That order matters: the
preemption check can't switch threads while interrupts are still off, so doing it the other way
round would miss a reschedule.

## Mutexes

A spinlock costs every waiter a CPU. `sched::Mutex` costs waiters nothing, because they sleep. In
exchange it can't be taken in an interrupt handler or with preemption off, and it's a poor deal
for a few instructions.

```cpp
sched::Mutex lock;
{
  utils::NakedGuard guard{lock};
  ...  // may sleep, take page faults, and so on
}
```

The whole state is one word: the owner's thread pointer, with two flags in the low bits that a
thread's alignment leaves free. With nobody in line, locking and unlocking are one atomic operation
each.

When the lock is taken, a new arrival first checks whether the owner is running on another CPU.
If so, the owner will probably be done soon, so it watches for a moment before going to sleep.
Most critical sections are short, and avoiding a context switch is worth a lot. If watching doesn't
pay off, it gets in line. `try_lock_for()` with a non-positive timeout still passes an immediate
deadline into `lock_slow()` so an uncontended or bargeable lock is acquired before timing out. The
line is sorted by priority, and threads of equal priority keep their arrival order.

### Who gets the lock next

Unlocking wakes the first in line but doesn't hand it the lock. The woken thread needs a while to
get a CPU, and a thread that's already running can take the lock in the meantime. That's how a
busy lock keeps moving. The cost is that the woken thread may find the lock gone again, so jumping
the line has two limits:

- Only a thread at least as important as the first in line may do it. A low-priority thread that
  happens to be running can't delay a high-priority one.
- The first in line can only lose out this way once. After that it says so (the `HANDOFF` flag),
  and the next unlock gives it the lock directly.

### Priority inheritance

Picture a low-priority thread holding a lock that a high-priority thread needs, while a
medium-priority thread hogs the CPU. Neither of the other two can run, and the high-priority
thread is stuck behind the medium one. To prevent that, the owner of a lock competes at the
priority of the first thread in line for as long as it holds the lock, if that's higher than its
own.

That takes more than remembering one number. A thread can hold several contended locks, so it gets
the best of what they all offer, and falls back when it releases one. An owner can itself be
waiting for another lock, so whatever it inherits is passed on to that lock's owner, and so on down
the chain. Walking the chain can also find a deadlock, if it leads back to where it started and
nobody on the way has a time limit. That's a bug in the caller, and it ends the kernel. The walk
only goes as far as priorities change, though, so getting past it proves nothing.

Only `Mutex` does this. A `Semaphore` or `CondVar` has no owner to lend a priority to.

### Inside the mutex

With the mutex's `m_wait_lock` free, there's a line exactly when the `WAITERS` flag is set. Almost
everything depends on that. With the flag set, ownership can't change without going through
`m_wait_lock`. Without it, nobody needs to look at the line to take or release the lock.

The internal locks are taken in this order: `Mutex::m_wait_lock`, then `Thread::m_pi_lock`, then a
run queue. Walking the priority chain goes from a thread to the next mutex, against that order, so
it only ever uses `try_lock()` and backs off when it can't get one.

## Waiting for something to happen

All the waiting tools are built on `WaitQueue`:

```cpp
// One side
queue.wait([&] { return ready.load(std::memory_order_acquire); });

// The other side, which may be an interrupt handler
ready.store(true, std::memory_order_release);
queue.wake_all();
```

The condition is whatever the waiter says it is, and it must be true by the time someone calls
wake. A wake can't get lost, wherever it lands during a wait: the waiter is in line and marked as
blocked before it checks the condition for the last time, so either that check sees the change,
or the waker sees the waiter.

The waiter checks the condition without holding the queue's lock. That way a slow condition never
holds up a waker. It also means a condition must not block, because it runs while the thread is
already marked as blocked.

Waiters leave in the order they came, and that's the only promise. A thread that arrives at the
wrong moment can take what the first waiter was woken for, in which case that waiter goes back to
the end of the line. A woken thread can also find its condition false for the same reason, so
waits always check again, and the `wait*()` functions do that for you.

### The tools built on it

| Tool | What it's for | Note |
|---|---|---|
| `Semaphore` | a count of available things | taking and giving are one atomic operation while tokens are available |
| `CondVar` | waiting for a condition a `Mutex` protects | the waiter gets in line before it releases the mutex, so nobody can change the condition and notify in between |
| `Completion` | one event, waited for by any number of threads | safe to free right after `wait()` returns |
| `Latch` | a `Completion` that takes several events | `count_down()` until it opens |
| `sleep_for()`, `sleep_until()` | waiting for a time | no queue of sleepers, see below |

A `CondVar` wakeup is no promise about the condition, only that someone notified. Another thread
can get to the mutex first and change everything, which is why the condition goes in a loop:

```cpp
utils::NakedGuard guard{lock};
while (!queue_has_work()) {
  not_empty.wait(lock);
}
```

### Why `Completion` exists

```cpp
sched::Completion done;
start_request(&done);
done.wait();
// `done` can go away here, even if the other side is still inside complete_all()
```

The thread that hears "it's finished" often frees whatever it was about, including the
`Completion`, while the thread that said so is still on its way out of the call. `complete_all()`
never touches the object after waiters can see the result, and `wait()` doesn't return before
`complete_all()` is done with it.

That's also why you shouldn't put a `Mutex` or a `Semaphore` inside an object that the last
unlock or release might free. `unlock()` can still be touching the mutex after the next owner has
it, and `release()` can still be touching the semaphore after the thread it woke is done.

### Sleeps and timeouts

There's no queue of sleeping threads. The timer code already keeps a sorted list of deadlines per
CPU and programs the hardware for the first one, so a sleep is just an `Alarm` on the sleeper's
own stack: one timer that wakes one thread. The same `Alarm` puts a time limit on any other wait.

The timer's interrupt handler never touches the thing being waited on. The waiting thread checks
`rang()` along with whatever else it waits for, and cleans up after itself. Letting the alarm go
out of scope stops it, even if it's firing on another CPU at that moment, which is what makes it
safe to keep on the stack.

`cancel_sleep(thread)` ends a thread's current sleep, or its next one if it isn't asleep yet. That
second part is what makes it reliable: a thread about to fall asleep hasn't missed it.

A sleep with `SleepMode::Killable` also ends when a user thread is told to exit. The `time_sleep`
system call asks for that, so a sleeping thread doesn't hold up its process's exit. The kernel's
own sleeps (back-offs that user threads run too) use the default, `SleepMode::Plain`, and aren't
cut short. `KillableWait` (`sched/scheduler.hpp`) is the same idea for any wait: IPC,
notifications and `wait_child()` use it.

## RCU: reading without locks

Some data is read constantly and changed rarely: the interrupt handler lists, the list of heap
caches, the shrinker registry, the address space a page fault searches. Making every reader take
a lock would make every reader pay for writers that almost never come.

RCU (read-copy-update) lets readers go in with no lock at all. A writer never frees something it
unlinked, because a reader might be halfway through it. Instead it retires the object, and the
object is freed once every reader that could have seen it has left. Readers arriving later can't
find it anymore, so they don't count.

```cpp
rcu::Ptr<Route> g_route;

// Reader, in any context, NMIs included: no lock, and no shared cache line.
{
  rcu::ReadGuard rcu;
  if (const Route* route = g_route.load(rcu)) {
    use(route->gateway);
  }
}

// Writer, kept apart from other writers by a lock of its own:
g_route.replace_and_retire(new Route{...});
```

### Readers

A read section is a `ReadGuard`. It keeps the thread on its CPU (so no sleeping) and marks the CPU
as reading in a word of its own: the nesting depth in the low byte, and above it a count of
finished outermost sections. Entering is one locked increment of that word and leaving is one plain
update, both on a cache line nobody else writes.

The increment has to be a locked instruction. A writer decides whom to wait for by reading that
word after unlinking. On x86, a plain store can sit in the store buffer while later loads already
run, so the reader could find the old pointer while the writer still saw it as idle, and the
object would be freed under it. A locked instruction drains the store buffer first, and the
writer's fence does the same on its side, so one of the two always sees the other.

Read sections nest up to 255 deep and work everywhere, interrupt handlers and NMIs included. Every
interrupt is in a read section already, since the interrupt manager dispatches them inside one.

### Writers

Retired objects collect in a batch per CPU, kept outside the objects, so nothing needs a special
field to be retirable. When a batch is full, or has waited a moment, it's sealed: the sealer looks
at every online CPU and writes down the ones in a read section, and how many sections each had
finished. That's the complete list the batch has to wait for, and each CPU on it is done as soon
as its count moves. This is the Hyaline idea, adapted for a kernel.

```text
 retire(obj) ---> current batch --seal--> waiting queue --readers gone--> ready --> freed
                  (per CPU)               (sealed in order)                         (in the same order)
```

What that buys:

- With no readers anywhere, the usual case, a batch has nothing to wait for.
- Otherwise it waits for exactly those readers, instead of for every CPU in the system to pass a
  "quiescent state" as classic RCU does. An idle CPU, or one busy elsewhere, holds nothing up.
- Readers never have to do anything. The writer's CPU can see for itself whether they're done, so
  a reader that went idle, or has been running user code for an hour, can't keep memory from
  being freed.

The owning CPU looks again every time it seals, and a 1 ms timer makes sure it looks at least that
often while anything waits. A retired object is usually freed within a couple of milliseconds of
its last reader leaving. Everything a CPU retires is reclaimed in the order it was retired.

Plain frees (`retire()`, `retire_raw()`) happen wherever the batch completes, interrupt handlers
included. Callbacks (`call_after_grace_period()`, and `retire()` of types with a destructor) run
in a deferred call on the retiring CPU, with interrupts on and no sleeping, and never inside the
code that retired them, so they can take the locks it held.

| Call | What it waits for |
|---|---|
| `rcu::synchronize()` | every read section running anywhere right now. Spins, answering IPIs, since sections are short |
| `rcu::barrier()` | everything retired anywhere before the call has been freed or run |
| `flush_local_batch()` | nothing: seals this CPU's batch now instead of later |

### Why not classic RCU

Classic RCU gives readers their sections for free, but finding out that every CPU has passed a
quiescent state needs hooks in the scheduler, the idle loop and the way back to user mode, and
takes milliseconds at best. Here a reader pays one locked instruction on a private cache line, and
the writer's side needs nothing from the rest of the kernel. (An earlier design, QSR-Hyaline, was
replaced by this one.)

### Sleepable RCU

A `ReadGuard` can't sleep, and that's what lets its writers wait without worrying. Some readers
have to sleep, though: a walk that may fault in a page, or one that takes a `Mutex`. Those use a
`SleepableDomain` of their own, and only writers of that domain ever wait for them, so a reader
that sleeps for a second holds up nobody else.

```cpp
constinit rcu::SleepableDomain g_tables{};  // g_tables.initialize() once the heap works

{
  rcu::SleepableReadGuard guard{g_tables};
  const Table* table = g_table.load(guard);
  lookup_that_may_fault_or_take_a_mutex(table);
}

Table* old = g_table.exchange(fresh);
g_tables.synchronize();
delete old;
```

A domain keeps two generations of per-CPU counters: read sections started and ended in each.
Readers can move between CPUs while they sleep, so only the sums across all CPUs mean anything.
`synchronize()` waits for one generation to drain, flips to it, and waits for the other. A
generation has drained when its starts and ends add up to the same number, and the order of the
sums matters: all the ends first, then a full fence, then the starts. The other way round could
count one reader's end against another reader's start while the second is still inside.

## Things that bite

- Never sleep, block on a `Mutex` or switch threads inside an RCU read section. In builds with
  assertions, `note_quiescent_state()` catches a thread that does.
- Call `can_sleep()` before anything that might sleep, and never sleep with preemption off.
- Spinlocks that interrupt handlers also take must be held with interrupts off (`IrqSaveGuard`),
  or a handler on the same CPU waits forever for its own thread.
- Lock order is documented where the locks live. For example, a run-queue lock comes before a
  timer-queue lock, and no code holds two run-queue locks.
- `rcu::synchronize()` from inside a read section waits for itself. Interrupt handlers are always
  inside one.
- Wake functions are safe from interrupt handlers; the waiting functions aren't.

## Where to find it

| File | What's in it |
|---|---|
| `kernel/include/utils/locks/locks.hpp` | `QSpinlock`, `TicketSpinlock`, `RWLock`, `NullLock` |
| `kernel/include/utils/locks/guards.hpp` | the guards |
| `kernel/include/sched/mutex.hpp` | `Mutex`, with priority inheritance |
| `kernel/include/sched/wait_queue.hpp` | `WaitQueue` |
| `kernel/include/sched/semaphore.hpp`, `condvar.hpp`, `completion.hpp` | the tools built on it |
| `kernel/include/sched/sleep.hpp` | `Alarm`, `sleep_for()`, `cancel_sleep()` |
| `kernel/include/utils/rcu/rcu.hpp` | RCU: `ReadGuard`, `retire()`, `synchronize()`, `barrier()` |
| `kernel/include/utils/rcu/rcu_ptr.hpp` | `rcu::Ptr` |
| `kernel/include/utils/rcu/srcu.hpp` | sleepable RCU |
| `kernel/include/utils/rcu/hyaline.hpp` | the batches behind RCU |
