# Data structures

The kernel can't use the C++ standard containers: they throw on allocation failure, and the kernel
has no exceptions. Some of the kernel's code also runs in interrupt handlers or with spinlocks
held, where allocating at all is out.

Kernel-independent containers (`AvlTree`, `SList`, `RingBuffer`, `Vector`, `BPlusTree`,
`FastHashMap`), allocation/lock policies (`containers/allocator.hpp`, `containers/lock_policy.hpp`),
live in `common/containers/include/` (`erebus::containers`) and `math/maths.hpp` lives in
`common/base/include/` (`erebus::base`), both under `KLIB_NAMESPACE` (`klib::` in the kernel,
`ulib::` in user space). Kernel bindings (`kernel/include/utils/containers.hpp`, `logger.hpp`,
`assert.hpp`) stay in `kernel/include/utils/`.

Picking one:

| You need | Use | Allocates? |
|---|---|---|
| a sorted set you can change from anywhere, even an interrupt | `AvlTree` | never |
| a big ordered map with fast lookups | `BPlusTree` | yes, but never fails halfway |
| a concurrent map from 64-bit keys to pointers | `HashMap` | yes |
| a list of things that link themselves | `SList` | never |
| a queue between CPUs | `RingBuffer` | never (fixed size) |
| a growable array | `Vector` | yes, and reports failure |

## Intrusive containers

`AvlTree` and `SList` are intrusive: each item carries its own links (an `AvlNode` or `SListNode`),
so putting an item into a container never allocates and can never fail. That's what makes them
usable in an interrupt handler or under a spinlock. The container doesn't own its items, and an
item has to stay put while it's linked.

### AvlTree

A balanced search tree. Every operation walks at most the tree's height, about 1.44 log2(n), and
nothing is amortized, so the worst case is always a few dozen steps, even with a million items.
Removing an item needs no search, since its node knows where it is.

The tree can keep extra data in each node about the node's subtree. After any change, it calls
`Traits::update()` on every node from the change up to the root, children first. The scheduler
uses this to find the earliest eligible deadline in O(log n) (see [scheduler.md](scheduler.md)).

```cpp
struct ByDeadline {
  static bool less(const Timer& a, const Timer& b) { return a.deadline() < b.deadline(); }
  static void update(Timer&) {}
};
klib::AvlTree<Timer, ByDeadline> timers;
```

Items that compare equal stay in the order they went in. The order must not change while an item
is in the tree.

An item can derive from `AvlNode` or hold one as a member (`AvlMemberNode`). The member form keeps
the item a standard-layout type, which matters for anything that's in the per-CPU area: its
accessors use `offsetof()`.

### SList

A singly linked list. Instead of ending in null, a list ends in a sentinel node shared by every list
of its type. That leaves null free to mean "not on any list", so `is_linked()` is exact, and linking
a node twice trips an assertion in debug builds. An item can be on several lists at once, with a
`Tag` type telling the links apart.

A list may be declared before its item type is complete. That's how the per-CPU run queue holds
lists of threads without everything that includes the per-CPU area needing to know what a thread
is.

## BPlusTree

An ordered map for small, trivially copyable keys and values. Nodes are one cache line by default,
so a lookup touches about one cache line per level. Leaves are linked both ways, for range walks and
for "largest key not above X" lookups (`get_floor()`), which is how address spaces find the
mapping that contains an address.

An insert never fails halfway. Every node a split could need is allocated before the tree is
touched, so running out of memory leaves the tree as it was. The container is parameterized by an
`Allocator` (default `GlobalAllocator`) and an `RwLockPolicy` (default `NoLock`). If the allocator
satisfies `FixedSizeAllocator` and optionally provides `prepare_fixed()`, node allocations use the
fixed-size path and cache setup happens before acquiring the write lock. An empty tree allocates
nothing.

In the kernel, `kernel::utils::BPlusTree` (`kernel/include/utils/containers.hpp`) binds
`klib::BPlusTree` to `SlabAllocator` (per-node-layout `KmemCache`) and `PreemptRwLock<RWLock>`
(`klib::NoLock` for `NullLock`). In user space, `rt::heap::Allocator` and `rt::LockPolicy<rt::Mutex>`
plug into `ulib::BPlusTree`.

## HashMap

A concurrent map from 64-bit keys to pointers, split into independently locked shards (64 by
default). The container is parameterized by `Allocator` (default `GlobalAllocator`) and
`RwLockPolicy` (default `NoLock`).

Each shard is a Swiss-table style table: one control byte per slot holds 7 bits of the key's hash,
and lookups scan eight control bytes at a time with plain 64-bit arithmetic. Most hits and misses
are decided without looking at a single key.

The hash is one 64×64→128-bit multiply, folded. Every output bit depends on every input bit, so
keys that differ only in a few low bits (page numbers, aligned addresses) still spread out. The top
7 bits become the control byte, the next bits pick the shard and the low bits pick the slot, so
none of them correlate.

Deleted slots (tombstones) count toward the load factor. Lookups stop at the first group with an
empty slot, and without that rule, heavy erasing could leave no empty slot at all, and a miss would
never end.

The map stores pointers and doesn't own what they point to. Keeping the object alive after
`lookup()` returns is the caller's job. In the kernel, `kernel::utils::FastHashMap` binds
`klib::FastHashMap` to `KmallocAllocator` and `PreemptRwLock<RWLock>`.

## RingBuffer

A bounded lock-free queue for any number of producers (Dmitry Vyukov's design). Each slot carries a
sequence number that says whose turn it is, so producers and consumers only contend on their own
index, never on each other's. With a single consumer, the consumer side needs no atomic
read-modify-write at all. `PadSlots` gives every slot its own cache line, so producers filling
neighbouring slots don't fight over one.

`MpscRingBuffer` (one consumer) and `MpmcRingBuffer` (several) are the two flavours. The PMM's
deferred frees use the first, and the IPI inboxes use the same design in a copy of their own.

There's also a single-threaded fixed-size deque (`RingDeque`).

## Vector

`std::vector` for the kernel. Everything that allocates returns `std::expected`, and running out of
memory leaves the vector as it was. Elements must be movable without throwing. `swap_erase()`
removes an element in O(1) by moving the last one into its place, at the cost of the order.

## Smaller helpers

- `maths.hpp`: aligning, rounding division without overflow, powers of two, bit tests.
- `logger.hpp`: formatted logging to the serial console. `fatal()` logs and stops every CPU.
- `assert.hpp`: `KASSERT`, checked in debug builds only.

## Things that bite

- An intrusive item must not move, or be freed, while it's in a container.
- An `AvlTree` item's sort key must not change while it's in the tree.
- `SList::remove()` is O(n). Use `erase_after()` when you know the predecessor.
- `HashMap::size()` reads shards one at a time, so it's only a snapshot.
- `HashMap` gives you a pointer, not a reference count.

## Where to find it

- Shared in `common/containers/include/` (`erebus::containers`, `klib::` / `ulib::`):
  `containers/avl_tree.hpp`, `containers/linked_list.hpp`, `containers/ring_buffer.hpp`,
  `containers/vector.hpp`, `containers/bplus_tree.hpp`, `containers/hashmap.hpp`,
  `containers/allocator.hpp`, `containers/lock_policy.hpp`.
- Shared math in `common/base/include/` (`erebus::base`): `math/maths.hpp`.
- Kernel-only in `kernel/include/utils/`: `containers.hpp`, `logger.hpp`,
  `assert.hpp`. Locks and RCU are in [synchronization.md](synchronization.md).
