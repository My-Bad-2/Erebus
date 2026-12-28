# Memory

The kernel has to answer two different questions about memory. Which pieces of physical RAM are
free right now? And what does each address a program uses actually point at? The first is the job
of the physical memory manager (PMM), the second of the virtual memory manager (VMM). Between them
sits the heap, which serves the kernel's own small objects.

```text
  +-------------------------------------------------------------+
  |  VMM   address spaces, VMAs, VM objects, page tables, TLBs   |  memory/vmm/
  +-------------------------------------------------------------+
  |  Heap  KmemCache, kmalloc(), operator new/delete             |  memory/heap.hpp
  +-------------------------------------------------------------+
  |  PMM   NUMA nodes -> zones per mobility -> buddy free lists  |  memory/pmm/
  +-------------------------------------------------------------+
```

`memory::initialize()` brings the three up in that order, and each layer only depends on the ones
below it. The PMM needs memory for its own bookkeeping before the heap exists, so it starts with a
small early region sized from enabled SRAT memory entries (`TopologyParser::estimate_max_nodes()`
rather than `MAX_NUMA_NODES`) and a private bump allocator. When `initialize()` returns, the CPU is
running on the kernel's own page tables instead of the ones the bootloader built.

## Addresses that can't be mixed up

To the CPU, physical and virtual addresses are both just integers, which makes them very easy to
confuse. The kernel wraps them in two types, `PhysicalAddress` and `VirtualAddress`, that
deliberately don't convert into each other. You can't even build a `PhysicalAddress` from a
pointer, because a pointer is always virtual.

The only sanctioned bridge is `DirectMap`. Every byte of physical memory the kernel manages is
also mapped at `phys + base()` in the upper half of the address space (the higher-half direct
map, or HHDM). The bootloader hands over the base once, and after that both directions are a
single add or subtract.

## Physical memory

### The buddy allocator

The PMM hands out naturally aligned blocks of 2^order contiguous 4 KiB frames, from a single page
up to 1 GiB (order 18). It does this with a buddy allocator, the classic design for exactly this
job:

- Free memory sits in one list per order.
- To allocate, take the smallest free block that's big enough and split it in halves until it's
  the right size, putting the unused halves back on their lists.
- To free, merge the block with its "buddy" (the block whose frame number differs only in bit
  `order`) for as long as the buddy is also free and the same size.

A bitmap of non-empty orders finds the smallest usable block with `std::countr_zero()` (`bsf` on
the `x86-64-v2` baseline, `tzcnt` when built with BMI1).

Every 4 KiB frame has a 64-byte descriptor, a `Page`, in one big array indexed by frame number (the
vmemmap). Converting between a frame and its descriptor is pointer arithmetic. A descriptor holds a
reference count, some flags, the frame's topology, and a union whose meaning depends on who owns
the frame: a free block's list links, a slab's bookkeeping, or which page of which VM object it
holds.

The reference count is what keeps a frame from being freed. `free_pages()` drops one reference and
only returns the block when the count reaches zero. It's also how a frame gets pinned: a device
that writes to a frame holds a reference of its own, and a frame with more than its owner's one
reference never moves.

### Three kinds of memory on every node

Every NUMA node splits its memory into one zone per mobility class:

| Class | For | Why separate |
|---|---|---|
| `Unmovable` | kernel memory that can never move | so it doesn't land in the middle of regions that could otherwise be cleaned up |
| `Movable` | user pages and VM object pages | these can be moved, which is what lets compaction build huge pages |
| `Reclaimable` | caches the kernel can drop | can be given back under pressure |

Keeping long-lived kernel allocations out of the movable zone is what keeps that zone compactable.
When a zone runs dry, its node steals a block from a sibling zone and keeps the remainder, so the
next requests of that class find memory without stealing again.

### Keeping the common case fast

Three things sit in front of each zone's locked core:

- Per-CPU caches. Most allocations are a single page and get freed shortly afterwards on the same
  CPU, so each CPU keeps a small stack of free blocks for orders 0 to 3 and rarely touches the zone
  lock. Freshly freed blocks are reused first, since their cache lines are likely still warm.
- Deferred frees. A CPU on another NUMA node doesn't take the zone lock across the interconnect.
  It drops the freed block into a ring, and whoever takes the lock next merges it in.
- Watermarks (1%, 3% and 5% of the zone). Falling below them wakes the background daemons.

Blocks in per-CPU caches or the deferred ring don't count as free, so free-memory figures are a
lower bound.

### Which node an allocation comes from

`Router` sends an allocation to the calling CPU's node. If that node is out of memory, it falls
back to other nodes in an order worked out at boot: same memory tier first, then slower, then
faster, then by distance and bandwidth from the firmware's tables (SRAT, SLIT and HMAT). Nodes
further than 800 ns away are never used as fallbacks.

A small bitmap remembers nodes that recently ran completely dry, so fallbacks don't keep hammering
their locks. It's only a hint: the preferred node is always tried, and the mark clears the moment
anything is freed back to that node.

### The daemons

Each node has two background threads.

`kreclaimd/N` takes back what the kernel holds without needing it. It drains the CPU caches first,
since that's cheap, then asks every registered shrinker (empty slabs, cached thread stacks, and so
on) until every zone is above its high watermark again.

`kcompactd/N` builds free blocks of the sizes that allocations failed to get even though there was
enough free memory in total. It drains the CPU caches first, which lets free blocks merge with
their buddies again, then moves pages out of the way for blocks up to 2 MiB.

Neither daemon spins. A pass that didn't help is followed by a pause that grows each time (from
10 ms to 1 s), so a node that's simply full costs one pass every so often and nothing in between.

### Shrinkers

A lot of memory looks used to the PMM but isn't needed: empty slabs a cache keeps for the next
burst, stacks kept for the next thread. Each holder registers a `Shrinker`, and the reclaim daemon
calls them all when its node runs low. This keeps the daemon inside the memory layer while the
caches it empties live in the layers above: they come to the daemon, so it never needs to know
about them.

Shrinkers may sleep, so the daemon walks the registry inside a sleepable RCU read section. The walk
takes no lock however long the calls take, and unregistering a shrinker waits until no walk can
still call it.

## The heap

`KmemCache` hands out objects of one fixed size, carved from slabs (blocks of 2^order pages from
the PMM). It follows Linux's SLUB closely:

- Every CPU owns at most one active slab and allocates from it without atomics: first from a list
  of objects it freed itself, then by bumping through memory never used before.
- Objects freed by another CPU go onto the slab's lock-free remote free list. The owner grabs that
  whole list in one go when it runs out.
- When a CPU moves on from a slab, the slab goes to a short per-CPU partial list, to its node's
  partial list, back to the PMM if it's empty, or nowhere if every object is in use.

`kmalloc()` rounds requests up to a power of two between 8 bytes and 32 KiB and serves each size
from a cache of its own. Larger requests go straight to the PMM. `kfree()` tells the two apart from
the frame's descriptor, since every frame of a slab records its cache.

Empty slabs aren't returned to the PMM straight away. A node keeps a few for the next burst and
each CPU a few partial ones, and the reclaim daemon takes them back under pressure through
`shrink_node()`. Every cache is on one list for this, walked in an RCU read section so caches can
come and go while a shrink runs.

Two debugging aids cost time on every allocation and free: a red zone (a guard word after every
object, checked on free, which catches overruns) and poisoning (freed objects filled with a
pattern, checked on allocation, which catches use after free).

## Virtual memory

### Page tables

`PageMap` is one x86-64 page table tree, 4 or 5 levels deep.

All address spaces share the same kernel page tables. The very first `PageMap` becomes the kernel
map and fills its upper half (top-level slots 256 to 511) with empty tables. Every later map copies
those 256 slots, so a kernel mapping made through any of them shows up in all of them, and only the
lower half is private.

Page tables are walked by the hardware and changed by several CPUs at once, so every entry is
updated with an atomic compare-and-swap, and code that loses a race reads the entry again instead
of trusting its old value. `walk_sc` and `probe_sc` dispatch 4-level vs 5-level page-table walks via
`StaticCall` (`memory::vmm::patch_static_calls()`). Ranges are mapped with the largest page size the
alignment allows, and an operation on part of a huge page splits it first. `map_1gb_sc`,
`unmap_1gb_sc`, `remap_1gb_sc`, and `clear_if_1gb_sc` dispatch 1 GiB leaf pages via `StaticCall`
when `Feature::GIB` is present; without hardware 1 GiB pages, a 1 GiB request uses a table of 2 MiB
pages.

### Keeping TLBs honest

The CPU caches translations in its TLB, and every CPU has its own. Any change that removes or
downgrades a translation has to reach every CPU that might have cached it before the change counts
as done. `ShootdownCoordinator::broadcast()` does that, and returns only when every target has
flushed, so the caller can free the old frames right away.

Kernel addresses go to every online CPU, since the kernel half is shared. User addresses go only
to the CPUs that ever loaded that map. All TLB paths dispatch via `StaticCall` (`tlb.cpp`):
`tlb_remote_shootdown` uses AMD `INVLPGB` on bare metal (`INVLPGB + PCID + !HYPERVISOR`) and IPIs
otherwise; `tlb_flush_everything` upgrades `CR3` reload through `CR4.PGE` toggle to `INVPCID
AllContexts`; `tlb_flush_pcid` / `tlb_flush_pcid_range` use `INVPCID` when supported or retire the
PCID slot locally; and `tlb_load_pagemap` switches between legacy `CR3` loads and `PCID + PGE`. A
CPU waiting for its targets keeps answering shootdowns aimed at itself, so two CPUs shooting at each
other can't deadlock.

PCIDs let the TLB keep translations of several address spaces at once, each tagged with a 12-bit
ID, so switching address spaces doesn't throw everything away. Each CPU hands out its own PCIDs and
remembers which map has which. When all 4095 are used, it starts a new epoch: flushes everything
and treats old assignments as stale. The table is keyed by a generation number instead of the map's
address, so a new map allocated at a dead map's address is never mistaken for it.

### Address spaces, VMAs and VM objects

```text
  AddressSpace
    |-- B+ tree of VMAs, by start address  (for lookups)
    |-- sorted list of the same VMAs       (for walking neighbours)
    |-- PageMap                            (the cached translations)
    |
    +-- VMArea [start, end) --> VMObject, from page object_offset on
                                   |-- pages it holds itself
                                   +-- parent (a shadow's original)
```

`AddressSpace::create()` makes one on the heap and returns `OutOfMemory` if there's no memory for
it or for its top-level page table: running out while starting a process is the process's
problem, not the kernel's. Only the kernel's own map, made at boot, stops the machine when it
can't be built.

A `VMArea` (VMA) is a contiguous range with uniform attributes. Its pages come from a `VMObject`,
a sparse array of physical pages. Anonymous memory gets a zeroed page the first time an offset is
touched. Wired VMAs (device memory, aliases) have no object: their page tables are filled in when
they're created, and they never fault.

`MemUnmapObjectRange` (`sys::mem::unmap_object_range`) lets a holder of a `SharedVmObject` with
both `CapRights::Write` and `CapRights::Manage` synchronously clear client PTEs and shoot down TLBs
for a page range across the object and its non-shadowed children (via `rmap::unmap_object_range`).
With `VmoUnmapFlags::None`, backing frames stay resident so the next fault sees updated bytes. With
`VmoUnmapFlags::DiscardPages`, unpinned pages (`get_ref() == 1`) are marked `migrating()`, drained
past an RCU grace period, unmapped, erased from `m_pages`, and freed so subsequent reads fault fresh
zeroes while keeping the object's reserved capacity quota intact.

Copy-on-write uses shadow objects. Forking a private mapping gives both sides a fresh, empty shadow
whose parent is the original. Reads fall through the chain to the first object that has the page,
and the first write copies the page into the writer's own shadow. The original is never written
again once it has shadows, which is what keeps the two sides apart.

New ranges go in one of two 32 TiB regions. Each has a bump pointer that moves up with a random gap
after every allocation, so freed ranges aren't reused right away. When a pointer reaches the end
of its region, the search starts over from the bottom and takes the first hole that fits.

### Page faults without a lock

Page faults are the one reader that runs on every CPU at once, so they take no lock at all while
the fast path is open. A fault finds its VMA and resolves itself inside an RCU read section.

When something wants to change the address space (map, unmap, protect, fork), it first closes the
fast path, waits one grace period so every fault already inside has left, and only then takes the
address space's lock. Faults arriving in the meantime take the slow path, which waits for the
lock. The first slow fault after the writers are done opens the fast path again. The tree and the
VMAs never meet a reader while they change, and a burst of writers pays for one grace period.

Two consequences:

- Demand-paged memory must not be touched with interrupts off. The fault might have to wait for a
  CPU that is itself waiting for this one to answer a TLB shootdown. For the same reason, the
  fault handler turns interrupts back on while it works.
- A stack can't grow from inside a read section, because growing is a writer and would wait for
  itself. User stacks fault from user code, which never is.

### The kernel reading and writing user memory

System calls copy to and from user memory through `AddressSpace::read_bytes()` and
`write_bytes()`, one page at a time through the direct map. Each page is treated like a page
fault: found, filled in and copied while writers are kept out. An unmap, protect or fork on another
thread therefore waits for the copy instead of freeing or sharing the page underneath it.

Translating first and copying later with nothing held would be simpler, but then another
thread's unmap could free the page while the copy is still writing to it.

### Device registers

`map_device_registers()` maps registers the kernel drives itself (IOAPICs, IOMMUs, the HPET, the
local APIC, PCI's ECAM windows) and claims them for good. User code that could map them would take
the hardware away from the kernel, so the `DeviceMemory` capability refuses claimed ranges. A
temporary mapping, such as a test's, goes through `kernel_space()->map_mmio()` instead, or the
range stays out of every driver's reach for the rest of the boot. When an unhinted 4 KiB MMIO
mapping covers at least one aligned 2 MiB physical frame, `AddressSpace::map_mmio()` aligns the
virtual base to 2 MiB and maps 2 MiB pages where virtual and physical addresses align.

## Moving pages

To make room for a huge page, compaction has to empty a block of physical memory by moving pages
somewhere else. That means finding every translation of a frame, which is what reverse mappings
are for.

### Finding every mapping of a frame

A frame holding a VM object's page records which object and which page. The object knows every VMA
that maps it and every shadow made from it, and the shadows know theirs. So the translations of a
frame are in the VMAs of that family that cover the page, unless a shadow on the way has a copy of
its own. That's one list entry per VMA (as in Linux and Zircon), not a list per frame, and it costs
nothing on the fault path.

### The move, step by step

```text
  1. marker in the slot          faults and kernel copies now get WouldBlock and retry
  2. grace period                those that found the old frame before the marker are done
  3. unmap every translation     user code can't write to the frame any more
  4. grace period                kernel copies that started before step 3 are done
  5. copy, swap, free            translations of the copy come back one fault at a time
```

Both grace periods matter. Without the first, a fault could map the old frame again after step 3.
Without the second, a kernel copy that started between steps 2 and 3 could write into the old
frame while it's being copied, or after. A grace period here is just a look at every CPU's reader
word, so it's cheap.

The move can't be preempted from step 1 to step 5. Kernel code that meets the marker while holding
a lock of its own spins until the page is back, and if the move were preempted on that same CPU it
would spin forever.

Pages move in batches of up to 32 pages and 2 MiB, which share their grace periods and TLB
shootdowns. That's what makes emptying a whole block affordable.

### What never moves

- Kernel memory (anything not in a movable object).
- Pinned objects. `VMObject::pin()` keeps every page where it is for good, and anything that hands
  out a physical address pins first.
- Frames with a reference from someone else, such as a device that can write to them.

### Compaction

`evacuate_block()` empties one block. It drains the CPU caches, takes every free part of the block
out of circulation (marked `Isolated`, so nobody allocates it meanwhile), and only then moves the
pages, keeping each emptied frame. Without that, the allocator would hand the block's own free
parts straight back as the destination of the next move. One evacuation runs at a time.

`compact()` picks the most promising partly used blocks and evacuates them. It's meant for the
huge-page sizes that come up all the time, up to 2 MiB. A free gigabyte made this way would cost
about a quarter of a million moves.

## Quotas

Anything user code asks the kernel to create takes kernel memory, and without a limit a process
could keep asking until there's none left. So each such object counts against a `Quota` from the
moment it's made until it's gone, and creation past the limit fails with `QuotaExceeded`.

A quota belongs to a tree of processes. A process shares the quota of the process that made it, so
starting more processes is no way around it. Every tree's quota sits under the root quota:

| Level | Limit |
|---|---|
| one process tree | half of RAM |
| all trees together | three quarters of RAM |

No tree can starve the others alone, and together they leave the kernel what it needs for page
tables, its heap and its caches, which nobody is charged for.

What counts is what memory may come to be, not what's in use right now. Memory filled in on demand
counts in full from the start, since it can grow that far without asking again. After a fork, each
copy-on-write side counts everything it might end up copying. This works like a strict overcommit
policy.

## Things that bite

- Never touch demand-paged memory with interrupts disabled.
- Freeing a block with no references left is a fatal error (a double free).
- Only the head of a free block is marked `Free`. Every other frame of a zone is `Active`, or
  `Isolated` while compaction holds it. Merging relies on this to tell a free buddy from a stale
  descriptor, so don't set those states by hand.
- A temporary device mapping must use `kernel_space()->map_mmio()`, not `map_device_registers()`.
- Hand out a physical address only after pinning the object.
- A move test must check what the object holds (evict, then read). A stale translation of the old
  frame hides lost writes.

## Where to find it

| File | What's in it |
|---|---|
| `kernel/include/memory/memory.hpp` | bring-up and constants |
| `kernel/include/memory/address.hpp` | `PhysicalAddress`, `VirtualAddress`, `DirectMap` |
| `kernel/include/memory/pmm.hpp` | the PMM's interface, compaction |
| `kernel/include/memory/pmm/page.hpp` | `Page`, the frame descriptor, and mobility classes |
| `kernel/include/memory/pmm/mobility-zone.hpp` | one buddy allocator and its watermarks |
| `kernel/include/memory/pmm/numa-node.hpp`, `router.hpp` | nodes and cross-node fallback |
| `kernel/include/memory/pmm/pcp_cache.hpp` | per-CPU page caches |
| `kernel/include/memory/pmm/daemon.hpp` | the reclaim and compaction daemons |
| `kernel/include/memory/pmm/bootstrap.hpp` | NUMA topology from SRAT, SLIT and HMAT |
| `kernel/include/memory/heap.hpp`, `kernel/src/memory/heap/` | `KmemCache`, `kmalloc()` (`slub.cpp`, `kmalloc.cpp`) |
| `kernel/include/memory/shrinker.hpp` | the shrinker registry |
| `kernel/include/memory/quota.hpp` | quotas |
| `kernel/include/memory/vmm/pagemap/` | page tables, TLB shootdowns, PCIDs |
| `kernel/include/memory/vmm/vma/vma.hpp` | `AddressSpace`, `VMArea` |
| `kernel/include/memory/vmm/vma/vm_object.hpp` | `VMObject` |
| `kernel/include/memory/vmm/rmap.hpp` | reverse mappings and page moves |
