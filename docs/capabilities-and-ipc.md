# Capabilities and IPC

In Erebus, a program can't do anything to a kernel object just by knowing its name or number. It
needs a capability: an unforgeable token, kept by the kernel, that names one object and says what
the holder may do with it. Handing someone a capability is how you give them access, and giving
fewer rights or a badge on the copy is how you limit it.

IPC (inter-process communication) is how programs talk to each other and to their drivers. In a
system where drivers and services run in user space, almost everything goes through it, so it has
to be fast.

## Capabilities

A capability is a slot in a `CSpace` (capability space). Each slot holds:

- a pointer to the kernel object,
- the rights the holder has on it,
- a few flags,
- a badge, a number the receiver of a message sees, which tells it who sent it.

A thread does things by naming a slot with a `CapId`. What a thread may do is exactly what its
CSpace holds, and nothing else.

### Kinds of objects

| Type                                                   | What it is                                                       |
|--------------------------------------------------------|------------------------------------------------------------------|
| `Endpoint`                                             | a meeting point for synchronous messages                         |
| `Notification`                                         | a word of bits for asynchronous signals                          |
| `Reply`                                                | the right to answer one call, once                               |
| `VmObject`                                             | memory that can be mapped into several address spaces            |
| `CSpace`                                               | a capability space                                               |
| `Thread`, `Process`                                    | a thread or a process                                            |
| `Mmio`, `IrqHandler`, `DmaPool`, `DmaDomain`, `IoPort` | device registers, interrupts, DMA memory and x86 I/O port ranges |
| `Iommu`, `IrqControl`, `DeviceMemory`                  | the power to make the first four above                           |

The device kinds are described in [devices.md](devices.md).

### Rights

| Right        | Allows                                                             |
|--------------|--------------------------------------------------------------------|
| `Read`       | receive on an endpoint, wait on a notification, map read-only      |
| `Write`      | send or call, signal, map writable                                 |
| `Execute`    | map executable                                                     |
| `Grant`      | send capabilities along with a message                             |
| `GrantReply` | let the reply to a call carry capabilities back                    |
| `Mint`       | make copies with a new badge, or a capability to part of an object |
| `Revoke`     | revoke everything derived from this original                       |
| `Manage`     | configure the object (bind, acknowledge, see physical addresses)   |

A copy can only have fewer rights than its source. Asking for more fails with
`PrivilegeEscalationDetected`. `CapRights::ServerEndpoint` includes `GrantReply` alongside
`Read | Write | Grant | Mint | Revoke | Manage` so services can mint `ClientCall` (`Write |
GrantReply`) handles for public discovery without triggering `PrivilegeEscalationDetected`.

### The CSpace

A CSpace is a two-level table: 256 nodes of 256 slots, so at most 65536 capabilities. Nodes are
allocated as the table fills up.

A `CapId` holds the slot's index and the slot's generation. The generation moves on every time a
slot is emptied, so an old ID that names a reused slot finds nothing instead of someone else's
capability.

Every system call looks up a capability, so lookups take no lock. They run in an RCU read section
and read a slot the way a seqlock reader would: the header, then the rest, then the header again.
If anything changed in between, the header changed too. Anything that changes a slot holds the
CSpace's lock.

To fit a slot in 16 bytes, the header packs the object's address with the type, rights, flags and
part of the generation. Objects are 16-byte aligned and canonical, so bits 4 to 47 are all of the
address. That only holds with 4-level paging. Under 5-level paging an object that doesn't fit is
refused, never stored truncated.

A CSpace is a capability object too, so it can be shared. Like any object, a cycle of references (a CSpace holding a
capability to something that holds the CSpace) keeps everything alive.
`clear()` breaks one, and `ThreadIpcContext::abandon()` drops its CSpace reference when a thread
exits so a `ThreadCap` stored in its own CSpace cannot form a self-cycle across process exit.

### How objects live and die

Every object is counted twice, for two different questions.

References answer "is the memory still needed?". Each capability slot holds one, and so does
kernel code that keeps the object past an RCU read section (a `CapRef`). When the last reference
goes, the object is destroyed after a grace period, since readers may still be looking at it. The
destruction happens on a kernel thread, because tearing an object down may sleep (unregistering an
interrupt handler does).

Capability counts answer "can anyone still reach it?". When the last capability goes, the object is
told (`on_unreachable()`), even if references remain. An endpoint uses this to wake the threads
waiting on it, which nobody could ever reach otherwise.

Objects made for user code also count against a memory quota from the moment they're created until
they're gone (see [memory.md](memory.md)). A CSpace charges its new nodes as it grows, and can fail
to grow when the quota is full.

### Revocation

A capability made by `CSpace::insert()` is the original. Copies and mints of it, and of those, are
derived, and each carries the object's revocation epoch from when it was made. `revoke()` on the
original moves the epoch on, and every derived capability of that object, in every CSpace, stops
working at once.

Nobody has to go and find the copies, so a revoke never walks other CSpaces. Derived capabilities
in the revoker's own CSpace are cleared right away. Elsewhere they keep their slot until deleted (`CSpace::remove()`
lets `take_locked()` clear revoked entries), and do nothing in the meantime.

### Flags

| Flag       | Meaning                                                           |
|------------|-------------------------------------------------------------------|
| `OneShot`  | used once (a `Reply`); can be moved but never copied              |
| `Badged`   | has a badge, which can't be changed any more                      |
| `Pinned`   | can't be deleted or moved; goes with its CSpace, or by revocation |
| `Original` | made by `insert()`; can revoke what was derived from it           |

## Messages and endpoints

An endpoint is a place to meet. A sender and a receiver come to it, and whichever arrives first
waits in its queue. The second takes the first off the queue, moves the message across, and wakes
it. Nothing is buffered, so a message is never copied twice, and a sender knows its message got
through when `send()` returns.

```text
  sender                    endpoint                 receiver
    |---- send(msg) ---------->|                         |
    |   (waits in queue)       |<-------- recv() --------|
    |                          |  receiver copies msg,   |
    |<-------- woken ----------|  wakes the sender ----->|
```

A message is a tag, a badge, and six words that travel in registers. Anything more comes from the
sender's `IpcBuffer` and goes to the receiver's: up to 57 more words, and up to four capabilities,
which move or copy between CSpaces on the way (`move` transfers use `CSpace::move()` directly with
rollback on failure so `CapFlags::Original` is preserved). `Endpoint::deliver()` strips kernel-only
tag flags while preserving the tag's status field for fault-handler answers. The kernel fills in
the badge from the sender's capability, so a server can tell its clients apart without trusting what
they say.

### Calls and replies

`call()` is a send that waits for an answer. The receiver gets the right to answer along with the
message, and either:

- answers with `reply()` before it receives again (`reply_recv()` does both in one go), or
- keeps the right for later as a one-shot `Reply` capability (`save_reply()`), which it can also
  hand to another thread.

A caller never waits forever. If the answer can't come any more, because the server moved on
without answering, or the `Reply` capability was dropped, or the server died, the call ends with
`NotFound`.

### Waiting

A thread waiting for IPC blocks like any other (see [scheduler.md](scheduler.md)), on the state in
its `ThreadIpcContext`:

```text
  Idle -> Sending / Receiving -> Matched -> (AwaitingReply) -> Done
```

The partner does the work and wakes the waiter through a `WakeList`. So the waiter may be destroyed
the moment it sees itself done, without the waker caring.

When the last capability to an endpoint goes, nobody can reach it any more. Threads waiting in it
are woken with `InvalidState`, and so is every later operation by anyone still holding a reference.

### Giving up on exit

A user thread told to exit stops waiting, whatever it waits for: a partner, a reply, or signal
bits. The same goes for its sleeps and its waits for a child (see
[synchronization.md](synchronization.md) and [processes.md](processes.md)). Otherwise a server that never answers, or a
fault handler that never does, would keep its
caller's process from ever ending.

The waiting thread does the giving up itself. Before it blocks, it marks itself killable in its
flag word. `request_exit()` sets the exit flag and reads that mark in one atomic step, and wakes
the thread if it was set, so the request can't fall between the thread's last look and its sleep.
Woken, the thread leaves:

- a queued send or receive is taken off the endpoint's queue, under the endpoint's lock;
- a call waiting for its answer moves from `AwaitingReply` to `Idle`, with a compare-and-swap;
- `Matched` means a partner is copying the message right now, so the thread yields until that's
  done. It can't sleep through it: a call goes on to `AwaitingReply`, which wakes nobody.

Whoever answers a call claims it first, with the opposite compare-and-swap, `AwaitingReply` to
`Matched`, so exactly one side wins. An answer to a caller that gave up gets `NotFound`.

The answerer may still hold the caller's pointer long after the caller gave up and its thread is
gone: in its `m_reply_to`, or in a saved `Reply`. So whoever keeps that pointer also keeps a
reference to the caller's `ThreadCap`, where the context lives, and drops it once it lets go.

This is only for user threads, which never start another IPC operation after an exit request:
they end on their way back to ring 3. Nothing stale can then mistake a later call for the one it
held. A kernel thread decides for itself when to stop, may use its context again, and so waits
as before.

### The IPC buffer

IPC only ever uses a buffer in kernel memory. System calls copy what a message needs between that
and the user's own `IpcBuffer`, so no user page is ever written behind the back of its address
space. A thread that never said where its buffer is can still send short messages, but IPC refuses
anything that would need the buffer.

## Notifications

A notification is a 64-bit word. `signal()` sets bits in it, and a wait takes every bit set since
the last wait and leaves the word clear. Many signals before a wait add up to one wakeup.

`signal()` never waits and works from anywhere but an NMI, interrupt handlers included. That's how a
device interrupt reaches its driver: an `IrqHandler` signals a notification.

A notification can be bound to a thread. The thread can then wait for a message and a signal at
once: `recv()` returns the bits as a message flagged `IsAsyncNotification` if they come first.

## Shared-memory rings

For traffic that's too heavy for a message per request, `IoRing` puts a submission queue and a
completion queue in shared memory. A client posts requests and a driver posts answers, both
lock-free, so neither side goes through the kernel while the other is busy.

The doorbell, a signal on a notification, only rings for a side that said it's going to sleep. That
side sets its flag, then checks its queue once more before waiting. The other side checks the flag
after posting. With a full fence on both sides, at least one of them always sees the other, so
nothing is left in a queue while its consumer sleeps.

## Threads and processes as capabilities

A `ThreadCap` is made with its thread, before the thread may run, and holds the thread's IPC
context. It learns about the thread's end through a hook, and whatever is done through it after that
finds the thread gone.

A thread can have a fault endpoint, set with `thread_configure` (0 names the calling thread, which
has no capability to itself). When the thread faults in a way the kernel can't resolve,
`ThreadCap::forward_fault()` turns interrupts back on and calls the endpoint through `send_fault()`,
labelled `PageFault` or `UserException`, with the details in the words. Any answer sends the thread
back to try again. An error in the answer, or no answer at all, ends the process (see
[processes.md](processes.md)). The `CapFault` label is reserved, and nothing sends it yet.

The faulting thread finds its own `ThreadCap` through its IPC context, which points back at the
cap it's part of (`ThreadCap::current()`). The thread holds a reference to that cap until it's
destroyed, so the pointer is always good for the thread itself.

A `ProcessCap` holds a reference to its process and to the process's CSpace, which the threads it
starts use. It can allocate and map memory in the process, start threads, fork, and wait for
children. See [processes.md](processes.md).

Neither touches a thread's scheduling. A thread's priority or CPU can only change in the ways the
scheduler offers, and it doesn't offer any for other threads yet.

## Things that bite

- A cycle of references through a CSpace keeps everything in it alive until `clear()`.
- A revoked capability in another CSpace still takes up its slot until deleted.
- `on_unreachable()` runs wherever the last capability went and must not sleep.
- An object you found in an RCU read section is only safe past the section with a reference (`try_add_ref()`), and that
  can fail if the object is already on its way out.
- Tests that count objects have to call `cap::reclaim_now()` first, since destruction is deferred.
- `set_user_buffer()` must not be called while the thread is in an IPC operation, since other
  threads read the buffer meanwhile.
- A context whose thread gave up a call (`m_gave_up`) must never start another operation. Debug
  builds check that.
- A notification waiter on its way out leaves the bits for others, and passes on a wake it may
  have taken from them.

## Where to find it

| File                                       | What's in it                                                           |
|--------------------------------------------|------------------------------------------------------------------------|
| `kernel/include/core/cap.hpp`              | types, rights, flags, `CapObject`, `CapRef`, revocation epochs         |
| `kernel/include/core/cspace.hpp`           | `CSpace`: lookup, insert, mint, copy, move, revoke                     |
| `kernel/include/core/ipc/message.hpp`      | `Message`, `IpcBuffer`                                                 |
| `kernel/include/core/ipc/endpoint.hpp`     | endpoints, calls and replies, `ThreadIpcContext`                       |
| `kernel/include/core/ipc/notification.hpp` | notifications                                                          |
| `kernel/include/core/ipc/io_ring.hpp`      | shared-memory rings                                                    |
| `kernel/include/core/ipc/invoke.hpp`       | IPC by `CapId`, what system calls use                                  |
| `kernel/include/core/ipc/object_cap.hpp`   | `ThreadCap`, `ProcessCap`                                              |
| `kernel/include/core/ipc/driver_caps.hpp`  | device capabilities (`kernel/src/core/ipc/{dma,ioport,irq,mmio,vmo}_cap.cpp`) |
