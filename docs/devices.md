# Devices

Erebus runs its drivers in user space. A buggy network driver then crashes its own process
instead of the machine, and it can be restarted. The kernel keeps only the parts that can't be
trusted to a driver:

- a driver can only touch the registers of the devices it was given,
- a device can only reach the memory its driver gave it,
- a device's interrupts reach its driver, and only that device can raise them.

Everything else (finding devices on the bus, setting them up, and driving them) happens in user
space, through capabilities the root task hands down.

```text
  root task
    |  gets at boot: IrqControl, DeviceMemory, IommuControl, IoPort, PCI config windows, RSDP, framebuffer
    +---> ACPI service     runs AML/uACPI, power events, routes _PRT INTx (via raw PCI config)
    +---> PCI bus driver   walks the buses, sizes BARs, finds capabilities, queries ACPI _PRT
    |       |  hands each driver: its 4 KiB of config space, MmioRegions for its BARs,
    |       |                     an IrqHandler, a DmaDomain or DmaPool
    |       v
    |     device driver    programs the device
    +---> FB service       maps the boot framebuffer (WC), renders VT100 console & client surfaces
```

## PCI configuration space

The kernel reads and writes PCI configuration space only to bring up the IOMMU, which has to be
running before any driver gets a device:

- VT-d names devices by a path from a bus through bridges, so following it means reading the bus
  numbers behind those bridges.
- An AMD-Vi unit is a PCI function itself, and the kernel points its MSI at a CPU for fault
  interrupts.

After that the kernel never touches configuration space again. Nothing in `drivers/pci` caches
anything or holds a lock a driver would need to know about.

Configuration space is reached through ECAM only (the ACPI MCFG table): 4 KiB per function, in one
uncached window per MCFG entry. A machine without an MCFG, such as QEMU's old i440FX, has no
configuration space as far as the kernel is concerned.

User space gets the windows themselves, as `Mmio` capabilities listed in the root task's boot
information (see [syscalls.md](syscalls.md)). The functions the kernel drives itself, which are
AMD-Vi units, are cut out (`pci::reserve()`), so a window can come in several pieces. Whoever could
write an AMD-Vi unit's configuration space could move its registers somewhere they can map, or
turn it off.

## The IOMMU

Without an IOMMU, a device can read and write any physical address. One bad pointer in a driver,
or one malicious device, and kernel memory is gone. An IOMMU sits between devices and memory. Every
DMA request carries the requester ID of the function that made it, and the IOMMU translates its
address (an IOVA) through the page tables of that function's domain, or refuses it.

Interrupts are writes to a special address range, so the IOMMU can check them too. With interrupt
remapping, every interrupt goes through a table entry that names the one source allowed to raise
it, and it can reach any CPU, whatever its APIC ID.

Erebus drives two kinds behind a `StaticCall` dispatch table (`iommu.cpp`): Intel VT-d (ACPI DMAR
table) and AMD-Vi (IVRS table). Once initialization picks the backend, `patch_backend_calls()`
rewrites the 11 frontend static calls (`poll_backend_sc`, `flush_domain_sc`, `flush_range_sc`,
`after_map_sc`, `attach_sc`, `detach_sc`, `remap_ioapic_sc`, `remap_msi_sc`, `retarget_sc`,
`release_sc`, `is_covered_sc`) directly to `vtd::*` or `amd::*`, leaving `after_map_sc` as a NOP
when map operations need no post-map flush (AMD-Vi, and VT-d without `RWBF` or caching mode).
`iommu::initialize()` turns on:

- DMA remapping, deny by default. A function that isn't attached to a domain reaches no memory at
  all. The exceptions are ranges the firmware says a device keeps using behind the kernel's back (VT-d RMRRs, AMD-Vi
  unity ranges), which stay mapped one to one for those devices.
- Interrupt remapping, when the hardware has it.

Without an IOMMU, everything here but `status()` fails with `NotImplemented`, and devices reach
physical memory directly, as they always did.

### Rules for mapping

- A frame mapped into a domain has to stay where it is and stay allocated while it's mapped. The
  mapper holds a reference on each frame, and the VM object is pinned (see
  [memory.md](memory.md)).
- `unmap()` returns once no IOTLB can still translate the range. Only then may the frames go.
- There's no other check on what a device writes, so nothing should be mapped writable that the
  device shouldn't write.

### Devices that cache translations

A PCIe function with Address Translation Services (ATS) asks the IOMMU for translations ahead of
time and keeps them in a cache of its own, the device IOTLB. That saves the IOMMU a walk for every
request, but it's one more cache that can still hold a page after `unmap()`.

A function is attached as one that caches only when the caller says so (`AttachOptions`), and only
on an IOMMU that supports it (`status().device_iotlb`, `NotImplemented` otherwise). The caller also
passes the invalidation queue depth from the function's ATS capability. From then on, every
`unmap()` and `detach()` ends with an invalidation sent to the function itself, after the IOMMU's
own caches, and returns only once the function has answered. The kernel doesn't turn ATS on in the
function: that's the PCI driver's job, after the attach.

On VT-d the context entry says the function may ask (its translation type in legacy mode, DTE in
scalable mode), and the invalidation goes through the queue as a device-TLB descriptor. On AMD-Vi
it's the device table entry's I bit and an INVALIDATE_IOTLB_PAGES command.

### Domains of two kinds

A domain is a second-stage one, the default, or a first-stage one (`create_domain(true)`, flag
bit 0 of `dev_domain_create`), whose tables are in the CPU's own format. VT-d makes first-stage
domains in scalable mode when its units walk first-stage tables; units that walk nothing else get
them anyway. AMD-Vi makes them with guest translation, which needs GTSup and GIoSup on every unit:
its first-stage tables are the guest (v2) tables, reached through a GCR3 table. Where there's no
way to make one, the call answers `NotImplemented`. `iova_limit()` says how far a domain reaches:
first-stage IOVAs stay below 2^47.

### PASIDs

A function can tag its requests with a PASID (Process Address Space ID) and work in several
address spaces at once, one per client for example. An attach with `AttachOptions::pasid` takes
only the requests that carry that PASID. The untagged requests are a separate attachment, made as
before, and each can go to a different domain. PASIDs run from 1 up to `status().pasid_limit`.

On VT-d, in scalable mode, any domain takes PASIDs (at most 32768, what one page of PASID
directory reaches).

On AMD-Vi only first-stage domains do. The device goes into guest mode: no host translation, and a
GCR3 table of the kernel's with the root of a domain for each PASID. Its untagged requests go
through PASID 0 (GIoV), which denies them while nothing is attached there, so nothing gets past the
unit untranslated. A device in guest mode gets a domain ID of its own, which tags what the units
cache for it, and every invalidation of a first-stage domain names the device's ID and the PASID (GN). A second-stage
domain and a first-stage one can't share a device: the second would be
nested under the first. The PASID limit is what every unit takes (PASmax), as far as the GCR3 table
levels reach (GLXSup, nine bits a level), and at most 16 bits, what the commands carry.

ATS works with PASIDs. Whether a function may ask for translations is set once for the whole
function (VT-d's DTE, AMD-Vi's I bit), so every attachment of a function has to agree on
`device_iotlb` (`InvalidState` otherwise). A tagged attachment's cache in the device is invalidated
PASID by PASID: VT-d's PASID-based device-TLB descriptor, AMD-Vi's INVALIDATE_IOTLB_PAGES with GN.

### Nested translation

With nesting, two sets of tables translate one after the other. The function's own first-stage
tables come first. Its driver builds them in memory mapped into the domain, and they hold IOVAs of
that domain, table pointers included. The domain's tables, which have to be second-stage ones, then
translate whatever the first stage gives. That's what a virtual machine monitor needs to let a guest
run its own IOMMU tables while it keeps the last word on what memory the guest's devices reach.

`AttachOptions::nested` attaches that way, with the IOVA of the first-stage root. The kernel can't
see the driver change those tables, so the driver calls `flush()` after each change, and the IOTLB
drops what it had for the domain.

- VT-d nests per PASID, with a first-stage page table as the root. It needs scalable mode, ECAP.NEST
  and both kinds of tables.
- AMD-Vi nests per device, with the guest's GCR3 table as the root (GCR3TRPMode makes it a GPA),
  `gcr3_levels` levels below it (GLX), and `untagged_first_stage` (GIoV) if the untagged requests go
  through the guest's PASID 0 too. The attach is the untagged requests'. It needs guest translation,
  GCR3TRPMode and InvalidateAll, as the guest's PASIDs are its own and only invalidating everything
  reaches them; for the same reason ATS isn't taken there (`NotImplemented`). Each nested attachment
  gets a domain ID of its own, as Linux does, so two devices with other guest tables on the same
  domain don't share IOTLB entries.

QEMU has none of the hardware for either, so nesting has never run on it; anywhere else without it
the attach answers `NotImplemented`.

### Device page tables

Both IOMMUs walk a tree shaped like the CPU's page tables: 512 entries per 4 KiB table, 3 levels
for 39-bit IOVAs, 4 for 48-bit, or 5 for 57-bit (`IoPageTable::create()` accepts 3–5 levels; VT-d
selects 5 levels when `SAGAW` advertises 57-bit second-stage support). Only the bits in an entry
differ, so `IoPageTable` serves both and picks the entry format when it's made. `IoPageTable::map()`
installs 4 KiB leaves (one VM object page at a time), while `Status::page_sizes` reports the page
sizes the hardware advertises (`4K`, `2M`, `1G`).

There are three formats: VT-d's second-stage tables, AMD-Vi's (v1), and first-stage tables, which
use the CPU's own format, for VT-d's first stage and AMD-Vi's guest (v2) tables alike. First-stage entries are all
marked user, since the IOMMU takes only
requests without supervisor privilege, and their accessed and dirty bits are set from the start, so
the IOMMU never has to write them back. They can't refuse reads, and their IOVAs stay in the lower
canonical half, below 2^47.

Some VT-d units don't snoop the CPU caches when they walk. They read memory, not what the CPU last
wrote, so for them every entry and every new table is flushed out of the caches before the unit is
told.

### VT-d

Each unit gets a root table of 256 buses, and a context table for each bus with something attached.
A function without a context entry can't do DMA at all. That's the whole of deny by default.

That's legacy mode. When every unit has scalable mode, the kernel takes it instead, because PASIDs
need it:

- A root entry points at two context tables, one for devfn 0 to 127 and one for 128 to 255.
- A context entry points at the function's PASID directory, a page of entries, each pointing at a
  table of 64 PASID entries. The PASID entry names the domain and its tables. Requests without a
  PASID use PASID 0.
- A function's context entry and PASID tables are made by its first attach and freed by its last
  detach, so a function with nothing attached still has no context entry.
- The queue takes 256-bit descriptors, which PASID-cache and PASID-based IOTLB invalidations need.

Domains are second-stage tables in both modes, unless they're made first-stage ones (see "Domains of
two kinds"), which scalable mode does when the units walk first-stage tables. Units that walk only
those, like QEMU with `fsts=on`, get first-stage domains whatever was asked.

Every cache a unit keeps is invalidated through its invalidation queue: batches enqueue descriptors
without touching `IQT` and advance the doorbell once per completion wait (a wait that writes a word
to memory, so a change is in effect when the function that made it returns). Units without a queue
are left alone. Every VT-d of the last decade has one, and interrupt remapping needs it.

VT-d also dispatches its own mode-specific paths through internal `StaticCall`s patched during
initialization (`flush_unit_mem` for all-coherent NOP, all-noncoherent `clflush`, or mixed per-unit
flushes; `sync_write_buffer` for `RWBF`; `qi_enqueue_sc` and `qi_commit_sc` for 16-byte legacy vs
32-byte scalable QI descriptors; and `attach_unit` / `detach_unit` for legacy vs scalable mode). During `take_over()`, register windows are expanded dynamically when `CAP.FRO` or
`ECAP.IRO` offsets fall past the initial DRHD mapping, and any failure rolls back `QIE`, `IRE`, or
`TE`.

Interrupt remapping uses one table per unit, shared by every function and I/O APIC pin behind it.
Its size grows with the CPU count (each CPU has 128 MSI vectors of its own): 128 entries per CPU
plus a few hundred for pins, from 1024 up to the format's limit of 65536. Interrupts in the old
compatibility format stay blocked once remapping is on.

### AMD-Vi

The units of a PCI segment share a device table with one 32-byte entry per requester ID. Every
entry is valid from the start and points at an empty page table, so a device in no domain has every
DMA request fault and logged. An entry that wasn't valid would let the device through untranslated.
Because AMD-Vi's command buffer is gated on `CONTROL.IommuEn` (`CmdBufEn` does not execute commands
while `IommuEn` is 0), `amd::initialize()` sets up the device table, rings, and mode bits with
`IommuEn` clear; `attach_reserved()` updates IVMD unity DTEs in memory without issuing commands;
and `amd::enable_dma()` sets `IommuEn`, marks each unit enabled, invalidates all caches, and runs
the initial completion wait (rolling back `IommuEn` and clearing `interrupt_remapping` if that wait
fails).

When an IVRS lists an IVHD type `0x10` block before a newer `0x11`/`0x40` block for the same unit,
`initialize()` re-reads `EXTENDED_FEATURES` and `EXTENDED_FEATURES_2` once `efr_sup` becomes true,
intersects features across all units afterward, and distributes IVMD `0x20` unity windows across all
segments.

With guest translation (see "PASIDs"), the control register turns it on (GTEn), and with nesting
also GCR3TRPMode. QEMU's AMD-Vi says it has GTSup but doesn't emulate it: a device entry without host
translation goes through untranslated there. It has no GIoSup, which the kernel requires as well,
so on QEMU the kernel never uses guest translation.

The command ring has 256 entries. A batch of commands writes its entries and advances the command
buffer tail register once before the completion wait; a batch that would fill the ring waits for
what's in it first, as some flushes send a command per attachment. When every unit advertises
`EFR.IASup`, the `invalidate_all_or_domain_sc` static call patches directly to
`INVALIDATE_IOMMU_ALL`, falling back per-unit to domain/device invalidations otherwise.

A device that has interrupts remapped gets an interrupt table of its own. Entries are 128 bits
when the unit can name 32-bit x2APIC IDs, and 32 bits otherwise; `write_irte_sc`, `move_irte_sc`,
and `clear_irte_sc` patch via `StaticCall` between the 32-bit basic and 128-bit wide formats. An
MSI picks its entry by the low bits of its data, which is where a multi-message function puts its
message number, so a block of messages gets a block of entries aligned to its size.

How many entries an MSI can index depends on the hardware:

| Mode                           | Entries per device                                |
|--------------------------------|---------------------------------------------------|
| normal                         | 512 (data bits 10:8 also carry the delivery mode) |
| 2048-entry mode, on every unit | 2048                                              |

Tables start at one page of entries and double when they run out. Entries in use keep their index,
and the old table is freed only once no unit can have it cached.

QEMU has no 2048-entry mode, and drops an MSI whose index is 512 or more.

An I/O APIC picks its AMD-Vi entry through the vector field of the redirection entry, so that field
holds an index, not a vector. The I/O APIC still acknowledges level-triggered interrupts by that
field, which is why the interrupt manager is told what's in it (see
[cpus-and-interrupts.md](cpus-and-interrupts.md)).

### Faults

A refused DMA request or interrupt is a fault. Each unit records them, and with fault interrupts on
it raises vector 0xF0 at the CPU that set it up, which collects them. `fault_count()` and
`last_fault()` report them, and the first few go to the log.

How that interrupt gets out depends on the unit. VT-d has registers of its own for it. An AMD-Vi
unit with x2APIC support uses its IntCapXT register, which names any 32-bit APIC ID. Any other
AMD-Vi unit has to go through its PCI function's MSI capability, which isn't remapped and names
only 8 bits: with a CPU above 255, the kernel collects faults by looking instead.

## Interrupts for drivers

A driver gets its device's interrupts through an `IrqHandler`, which signals a notification (see
[capabilities-and-ipc.md](capabilities-and-ipc.md)) every time one comes in. The driver waits on the
notification like on any other.

There are two kinds:

- An I/O APIC pin, for a PCI function's INTx line (or a legacy device). `IrqControl::create_gsi()`
  hands one out (more on pins below).
- An MSI. `IrqControl::create_msi()` gives a PCI function one or more MSI messages on a CPU of the
  driver's choice, each on a dynamic vector of that CPU. The device masks its own MSIs, if it can.

A multi-message MSI needs a block of vectors (or remapping entries) aligned to its size, up to 32,
because the function puts its message number in the low bits of the data. Interrupt `i` of the
block signals the `i`-th lowest bit of the badge, so one wait tells the driver which messages came.
With MSI-X, each table entry gets a handler of its own.

Without interrupt remapping, the message names the CPU and vector directly, and nothing stops
another device from sending the same message, just as nothing stops its DMA.

### INTx lines and shared pins

A PCI function without MSI raises its interrupt on an INTx line, which the board wires to an I/O
APIC pin. Which pin is written down in ACPI's `_PRT`, in AML. The kernel doesn't run AML, so
`user/acpi` runs full uACPI/AML in user space (`Op::RoutePciIrq`), and `user/pci`
(`acpi_irq.cpp`) queries it to resolve `_PRT` routing and allocate the pin from `IrqControl` by its
GSI number.

INTx lines are shared: several functions can sit on one pin. So a pin is a line that handlers
join, one per function:

- The first handler routes the pin to a CPU, at a vector from a small pool (0xD0 to 0xEF), the same
  on every CPU, as a pin's interrupt names one.
- A later handler joins if it agrees on trigger and polarity, and gets `InvalidArgument` if it
  doesn't. Pins the kernel takes for itself can't be joined.
- Every handler on the line hears every interrupt, since the kernel can't tell whose device it
  was. Each driver checks its own device.
- A level-triggered pin keeps firing as long as a device holds the line, so the kernel masks it
  when an interrupt arrives. It opens again once every handler that's listening has called
  `acknowledge()`, after dealing with its device. A handler without a notification doesn't count.
- The line goes when its last handler does.

### Moving an interrupt to another CPU

`IrqHandler::move_to()` moves a handler's MSIs to another CPU. Vectors belong to their CPU, so the
move takes new vectors there and gives the old ones back.

With interrupt remapping, the IOMMU entries are rewritten in place, one write each, and the
device's message stays the same. The move is done when `move_to()` returns.

Without remapping, the message itself names the CPU, so the driver has to write a new one into the
device, and the kernel doesn't touch configuration space. So a move has two steps:

```text
  move_to(cpu)     new vectors on the new CPU; the handler takes interrupts on both sets
  (driver writes the new message, with the function's interrupts masked meanwhile)
  finish_move()    old vectors given back
```

The second step also happens by itself, as Linux's `irq_complete_move()` does it: the function
only sends the new message once it has it, so the first interrupt that comes in on the new vectors
finishes the move. That runs on a worker thread, since giving the vectors back waits for them to
drain. `finish_move()` is then a way to finish sooner, and does nothing once the move is over. A
move is numbered, so a worker that arrives after the driver finished one move and started the next
leaves the new one alone.

Either way, an interrupt delivered to the old CPU just before the switch may still be waiting in
its local APIC. The kernel waits until it's taken before giving the old vectors back, so it still
signals the driver like any other.

## Device registers

A driver maps its device's registers through an `MmioRegion`. The PCI bus driver makes those from
`DeviceMemory`, which hands out any physical range except these (refused with `SecurityViolation`):

- usable RAM, bootloader-reclaimable memory, bad memory, and the kernel image (ACPI reclaimable and ACPI NVS regions are
  permitted so a user-space ACPI service can map firmware tables and NVS operation regions),
- registers the kernel drives itself: I/O APICs, IOMMUs, the HPET, the local APIC, and the ECAM
  windows (the root task gets those separately),
- the interrupt range at 0xFEE00000, where a CPU's write would reach its local APIC and a device's
  would be an interrupt,
- anything past the physical address width of the CPU.

Everything else is firmware's or a device's, and whoever holds `DeviceMemory` is trusted with it.
An `MmioRegion` can be cut into smaller ones (`derive()`) and mapped with a chosen cache mode.

## I/O ports

An `IoPort` capability covers a contiguous x86 port range `[base, base + count)` within the 16-bit
I/O space (`0x0000` to `0xFFFF`). The root task receives a single root capability covering the full
65,536-port space in `BootInfo::io_port`, and passes it to the ACPI service or cuts narrower ranges
from it with `derive()`.

Every derived range and every read or write rejects ports owned by the kernel, specifically the masked legacy 8259 PICs
(`0x0020`–`0x0021` and `0x00A0`–`0x00A1`), with `SecurityViolation`. ACPI-owned ports (`0xCF9` reset, `0xB2` SMI
command, `0x62`/`0x66` EC, `0x70`–`0x71` CMOS, `0x80` POST delay, PM1, and GPE blocks) remain available. Accesses must
be 1, 2, or 4 bytes wide and fit entirely within `[0, count)`.

## Memory for devices

There are two ways to give a device memory.

`DmaPool` is the simple one. Each buffer is a VM object of its own, filled at once, whose pages
never move or go away while it lives. Its pages come from the unmovable zone, so they don't get in
compaction's way either. `allocate()` maps the buffer into the driver and returns where each page
is for the device: its physical address, or its IOVA when a `DmaDomain` is given.

`DmaDomain` is the IOMMU's view, for drivers that manage their own memory. It maps pages of a
`SharedVmObject` at IOVAs the driver picks. Mapping pins the object and takes a reference on every
frame, so the frames stay put for as long as they're mapped, whatever happens to the object.
`unmap()` waits until no IOTLB has the mapping before dropping the references.

`IommuControl` creates domains and attaches PCI functions to them. The kernel doesn't check whether
the function exists. PCI belongs to the bus driver, and an IOMMU is as happy to translate for a
function that isn't there as for one that is. When the last capability to a domain goes, its
devices are detached at once, so they're free for another domain.

`SharedVmObject::translate()` needs `Manage` as well as `Read`: a physical address is the driver's
business, not that of everyone who can map the memory.

## Things that bite

- Without interrupt remapping, any device can forge any other device's MSI.
- During a move without remapping, mask the function's interrupts while writing the new message. A
  half-written message names neither CPU.
- On QEMU's AMD-Vi, MSI indexes of 512 and up are dropped.
- At most 16 functions can be reserved for the kernel (`pci::reserve()`). Past that the caller must
  not drive the function either.
- A temporary kernel mapping of device registers goes through `kernel_space()->map_mmio()`, not
  `map_device_registers()`, or `DeviceMemory` refuses the range for the rest of the boot.
- Nothing stops a writable DMA mapping from being written. Map read-only what the device only reads.
- Turn ATS on in a function only after attaching it with `device_iotlb`. Before that, nothing
  invalidates what it caches.
- A nested attachment's first-stage tables are the driver's. Call `flush()` after changing them, or
  the IOTLB keeps the old translations.
- On AMD-Vi a device has second-stage domains or first-stage ones, never both: PASIDs need the
  device in guest mode, which has no host translation.
- On QEMU's AMD-Vi nothing of guest translation, PASIDs or nesting has run on the device: the
  kernel's entries were only read back and checked against the specification, with the feature
  forced on.
- QEMU's edu is at devfn 0x18, so the upper half of a scalable root entry is only tested with the
  edu moved (`-device edu,addr=0x11.0`).

## Where to find it

| File                                         | What's in it                                                                                                                                                                         |
|----------------------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `kernel/include/drivers/pci.hpp`             | ECAM access, `reserve()`, config pieces for user space                                                                                                                               |
| `kernel/include/hal/iommu/iommu.hpp`         | the IOMMU interface                                                                                                                                                                  |
| `kernel/src/hal/iommu/iommu.cpp`             | IOMMU frontend, `StaticCall` dispatch, domain allocation                                                                                                                             |
| `kernel/src/hal/iommu/vtd/`                  | Intel VT-d backend (`init`, `dmar`, `qi`, `dma`, `irq`, `regs`)                                                                                                                      |
| `kernel/src/hal/iommu/amd/`                  | AMD-Vi backend (`init`, `ivrs`, `cmd`, `dma`, `irq`, `regs`)                                                                                                                         |
| `kernel/include/memory/vmm/io_pagetable.hpp` | device page tables                                                                                                                                                                   |
| `kernel/include/core/ipc/driver_caps.hpp`    | `IrqHandler`, `MmioRegion`, `DmaPool`, `DmaDomain`, `SharedVmObject`, `IommuControl`, `IrqControl`, `DeviceMemory`, `IoPort` (implemented in `kernel/src/core/ipc/{dma,ioport,irq,mmio,vmo}_cap.cpp`) |
| `kernel/src/core/syscall/device.cpp`         | the device system calls |
| `user/libs/libdma/`, `user/libs/libblk-server/` | user-space DMA/MMIO (`DmaContext`, `DmaBuffer`, `MmioWindow`) and block server framework (`BlockDriverServer`) |
| `user/pci/`, `user/acpi/`, `user/fb/`          | user-space PCI/PCIe, ACPI/uACPI, and framebuffer services (see [user-runtime.md](user-runtime.md)); `pci` marks active boot display controllers (`class == 0x03`, `Command.MemorySpace == 1`) as protected against unprivileged claims |
| `user/blk_mgr/`, `user/ramdisk/`               | user-space block device manager (GPT/MBR partition prober) and VMO RAM disk driver |
| `user/ahci/`, `user/nvme/`                     | user-space AHCI/SATA and PCIe NVMe block drivers (see [user-runtime.md](user-runtime.md)) |
