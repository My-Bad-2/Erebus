# System calls

A system call is how user code asks the kernel to do something it can't do itself: send a
message, map memory, start a thread. This page is the reference for every call, and at the end it
explains how a call travels into the kernel and back.

The kernel's side of the interface is `kernel/include/core/syscall/abi.hpp`, the user side is
`user/libs/libsys/include/sys/abi.hpp`, and the handlers are in `kernel/src/core/syscall/`.

Almost every call names a capability, so what a program may do is whatever its CSpace holds (see
[capabilities-and-ipc.md](capabilities-and-ipc.md)). A few kinds of object can be made from nothing
with `cap_create`. Interrupts, device registers, DMA, the IOMMU, threads and processes stand for
something real, so their capabilities only come from whoever already has them.

## Calling convention

A system call is a `SYSCALL` instruction.

| Register                   | Entry                            | Exit                                          |
|----------------------------|----------------------------------|-----------------------------------------------|
| RAX                        | Call number                      | Result, or `-error`                           |
| RDI, RSI, RDX, R10, R8, R9 | Arguments `a0` to `a5`           | Kept, unless the call returns something there |
| R12, R13                   | Message words 4 and 5 (IPC only) | Kept, unless the call returns a message       |

A failed call returns its `Error` code, negated, in RAX. A call that succeeds never returns a
negative value. The prototypes below show the result on success; any call can return `-error`
instead.

A call number is a family and a function within it. Each family has room to grow without moving
anyone else's numbers, and finding the handler is one lookup for the family and one for the
function, the same for every call:

```
 63                 12 11      8 7            0
[    must be zero    |  family  |   function   ]
```

A number with no handler, including one with a bit set above the family, fails with
`-NotImplemented`.

A capability argument is a `cap_t` in the low 32 bits of its register. Where an argument names a
process, a thread or a CSpace, 0 means the caller's own.

## Types

```c
typedef uint32_t cap_t;   // A capability: slot index in bits 0-19, generation in bits 20-31.
                          // 0 is the null capability.
typedef uint32_t pid_t;   // A process ID. ~0 means any child, where a child is asked for.
typedef uint64_t tid_t;   // A thread ID.

// A message as it travels in registers. Where a prototype takes one, it stands for registers, not
// memory: the call reads it from them, and a call that receives one leaves it there, with the
// sender's badge in RDI.
struct message {
  uint64_t tag;       // RSI
  uint64_t words[6];  // RDX, R10, R8, R9, R12, R13
};

// The tag of a message.
//   bits  0-6   length: words in the message, 0 to 63. Words 6 and up are in the IPC buffer.
//   bits  7-9   extra_caps: capabilities sent along, 0 to 4, described in the IPC buffer.
//   bits 10-15  flags: 1 = notification bits, not a message; 4 = something went wrong on the way,
//               see status; 8 = the sender waits for a reply.
//   bits 16-31  status: the Error that went wrong on the way, if flag 4 is set.
//   bits 32-63  label: whatever sender and receiver agree on.

// What a long message, and capabilities, go through. Named with ipc_set_buffer().
struct cap_transfer {     // 16 bytes
  cap_t src_cap;          // In the sender's CSpace. 0 to send nothing in this place.
  uint8_t rights_mask;    // Rights the receiver gets, of those the sender has.
  uint8_t move;           // 1 to move it, 0 to copy it.
  uint16_t reserved;
  uint64_t new_badge;     // 0 to keep the badge it has.
};

struct ipc_buffer {                    // 576 bytes, aligned to 64
  uint64_t overflow_words[57];         // Message words 6 to 62.        offset 0
  struct cap_transfer send_caps[4];    // What to send along.           offset 456
  cap_t recv_caps[4];                  // What came, in this CSpace.    offset 520
  uint8_t received_cap_count;          // How many of them arrived.    offset 536
};

enum cap_type {             // For cap_create(). The others cannot be made from nothing.
  CAP_ENDPOINT = 1,
  CAP_NOTIFICATION = 2,
  CAP_VM_OBJECT = 4,
  CAP_CSPACE = 8,
};

enum cap_rights {           // A bit mask, 8 bits.
  RIGHT_READ = 0x01,        // Receive, wait, map readable.
  RIGHT_WRITE = 0x02,       // Send, call, signal, map writable.
  RIGHT_GRANT = 0x04,       // Send capabilities along.
  RIGHT_GRANT_REPLY = 0x08, // Let the reply to a call carry capabilities.
  RIGHT_MINT = 0x10,        // Badge a copy, or make a part of the object.
  RIGHT_REVOKE = 0x20,      // Revoke what was derived from an original.
  RIGHT_MANAGE = 0x40,      // Configure the object, see where its memory is.
  RIGHT_EXECUTE = 0x80,     // Map executable.
  RIGHTS_ALL = 0xFF,
};

enum cap_flags {            // For cap_mint(), only CAP_PINNED may be asked for.
  CAP_PINNED = 0x04,        // Cannot be deleted or moved.
};

enum access_flags {         // A bit mask. Each call says which it takes.
  ACCESS_READ = 0x0001,
  ACCESS_WRITE = 0x0002,
  ACCESS_EXECUTE = 0x0004,
  ACCESS_STACK = 0x0800,    // Grows down when touched below its start.
  ACCESS_POPULATE = 0x1000, // Filled in at once, not on first touch.
};

enum page_size {
  PAGE_4K = 1,              // 0 means this too.
  PAGE_2M = 2,
  PAGE_1G = 3,
};

enum cache_mode {
  CACHE_WRITE_BACK = 0,
  CACHE_WRITE_THROUGH = 1,
  CACHE_UNCACHEABLE_MINUS = 2,
  CACHE_UNCACHEABLE = 3,
  CACHE_WRITE_COMBINING = 4,
  CACHE_WRITE_PROTECTED = 5,
};

struct dma_segment {        // 16 bytes
  uint64_t phys_addr;
  uint64_t size_bytes;
};

struct thread_stats {       // 48 bytes
  uint64_t switch_count;
  uint64_t voluntary_switches;
  uint64_t involuntary_switches;
  uint64_t total_runtime_ns;
  uint64_t last_switch_in_ns;
  uint64_t creation_time_ns;
};

struct memory_info {        // 40 bytes
  uint64_t total_bytes;     // RAM the kernel manages.
  uint64_t free_bytes;      // RAM free right now, about.
  uint64_t quota_used;      // What the caller's tree of processes is charged.
  uint64_t quota_limit;     // How far its quota goes.
  uint64_t quota_available; // What the caller can still be charged, right now.
};
```

## IPC (family `0x0`)

```c
/* 0x000 */ long  ipc_call(cap_t endpoint, struct message msg);
/* 0x001 */ long  ipc_reply_recv(cap_t endpoint, struct message reply);
/* 0x002 */ long  ipc_send(cap_t endpoint, struct message msg);
/* 0x003 */ long  ipc_try_send(cap_t endpoint, struct message msg);
/* 0x004 */ long  ipc_recv(cap_t endpoint);
/* 0x005 */ long  ipc_try_recv(cap_t endpoint);
/* 0x006 */ long  ipc_reply(cap_t saved_reply, struct message msg);
/* 0x007 */ cap_t ipc_save_reply(void);
/* 0x008 */ long  ipc_signal(cap_t notification);
/* 0x009 */ long  ipc_wait(cap_t notification);
/* 0x00A */ long  ipc_poll(cap_t notification);
/* 0x00B */ long  ipc_set_buffer(struct ipc_buffer* buffer);
```

- `ipc_call`, `ipc_reply_recv`, `ipc_recv` and `ipc_try_recv` return 0 and leave the received
  message in the message registers, with its badge in RDI. `ipc_call` receives the reply.
  `ipc_reply_recv` answers the last call it received, then waits for the next message.
- `ipc_try_send` and `ipc_try_recv` return `-WouldBlock` instead of waiting.
- `ipc_reply` answers the call saved as `saved_reply`, or the last call received if that is 0.
  It returns `-NotFound` if the caller is gone: its thread was told to exit while it waited.
- `ipc_wait` waits until the notification has bits set, then returns 0 with the bits in RDI.
  `ipc_poll` doesn't wait, and leaves 0 in RDI when no bits are set.
- `ipc_set_buffer` sets the thread's IPC buffer (64-byte aligned), or removes it with `NULL`.
  Without one, a thread can only send and receive what fits in registers.
- On register-only receives (`length <= 6`, `extra_caps == 0`), the kernel fast path does not
  touch `ipc_buffer` unless `KernelError` is flagged; readers must check `tag.extra_caps` rather
  than trusting stale `received_cap_count` values left over from an earlier message.

## Capabilities (family `0x1`)

```c
/* 0x100 */ cap_t cap_create(enum cap_type type, uint64_t size, enum page_size page_size);
/* 0x101 */ cap_t cap_mint(cap_t src_cspace, cap_t src, cap_t dst_cspace,
                           uint8_t rights, uint64_t badge, uint8_t flags);
/* 0x102 */ cap_t cap_copy(cap_t src_cspace, cap_t src, cap_t dst_cspace, uint8_t rights_mask);
/* 0x103 */ cap_t cap_move(cap_t src_cspace, cap_t src, cap_t dst_cspace);
/* 0x104 */ long  cap_delete(cap_t cspace, cap_t cap);
/* 0x105 */ long  cap_revoke(cap_t cspace, cap_t original);
```

- `cap_create` returns the original capability to a new object, with every right, in the
  caller's CSpace. `size` and `page_size` only matter for `CAP_VM_OBJECT`. The object counts
  against the caller's quota for as long as it exists, and the call fails with `-QuotaExceeded`
  when the quota is full.
- `cap_mint` sets `badge` unless it is 0. Setting a badge needs `RIGHT_MINT`.
- `cap_revoke` returns the number of capabilities it revoked.
- Using a CSpace other than your own needs rights on it: `RIGHT_READ` to take from it (`RIGHT_WRITE` for `cap_move`),
  `RIGHT_WRITE` to put into it or delete from it, and
  `RIGHT_REVOKE` to revoke in it.

## Memory (family `0x2`)

```c
/* 0x200 */ void*    mem_allocate(cap_t process, size_t size, uint32_t access,
                                  enum page_size page_size, void* hint);
/* 0x201 */ long     mem_protect(cap_t process, void* address, size_t size, uint32_t access);
/* 0x202 */ long     mem_unmap(cap_t process, void* address);
/* 0x203 */ void*    mem_map_object(cap_t process, cap_t object, uint32_t access,
                                    size_t first_page, size_t pages, void* hint);
/* 0x204 */ cap_t    mem_derive_object(cap_t object, size_t first_page, size_t pages,
                                       uint8_t rights);
/* 0x205 */ long     mem_resize_object(cap_t object, size_t pages);
/* 0x206 */ uint64_t mem_translate_object(cap_t object, size_t page);
/* 0x207 */ long     mem_info(struct memory_info* out);
```

- `mem_allocate` takes `ACCESS_READ`, `ACCESS_WRITE`, `ACCESS_EXECUTE`, `ACCESS_POPULATE` and
  `ACCESS_STACK`. The whole range counts against the quota from the start.
- `mem_protect` takes `ACCESS_READ`, `ACCESS_WRITE` and `ACCESS_EXECUTE`. Only anonymous memory
  can gain permissions; other memory can only lose them.
- `mem_unmap` unmaps the mapping that starts at `address`.
- `mem_map_object` takes `ACCESS_READ`, `ACCESS_WRITE`, `ACCESS_EXECUTE` and `ACCESS_POPULATE`, as
  far as the object's capability allows. `pages` of 0 maps to the end of the object.
- A `hint` of `NULL` lets the kernel choose the address. Any other hint is where the mapping goes.
- `mem_translate_object` returns a page's physical address, filling the page in first. It needs
  `RIGHT_MANAGE` as well as `RIGHT_READ`, because physical addresses are for whoever drives a
  device, not for everyone who maps the object.

## Devices (family `0x3`)

```c
/* 0x300 */ long  dev_irq_bind(cap_t irq, cap_t notification, uint64_t badge);
/* 0x301 */ long  dev_irq_ack(cap_t irq);
/* 0x302 */ void* dev_mmio_map(cap_t process, cap_t region, size_t offset, size_t length,
                               void* hint);
/* 0x303 */ cap_t dev_mmio_derive(cap_t region, size_t offset, size_t size,
                                  enum cache_mode cache, uint8_t rights);
/* 0x304 */ void* dev_dma_alloc(cap_t pool, size_t size, enum cache_mode cache,
                                struct dma_segment* segments, size_t max_segments,
                                cap_t domain);
/* 0x305 */ long  dev_dma_free(cap_t pool, void* buffer);
/* 0x306 */ cap_t dev_domain_create(cap_t iommu, uint64_t flags);
/* 0x307 */ long  dev_domain_attach(cap_t domain, cap_t iommu, uint64_t function,
                                    uint64_t flags, uint32_t pasid, uint64_t first_stage_root);
/* 0x308 */ long  dev_domain_detach(cap_t domain, cap_t iommu, uint64_t function,
                                    uint64_t flags, uint32_t pasid);
/* 0x309 */ long  dev_domain_map(cap_t domain, cap_t object, size_t first_page, size_t pages,
                                 uint64_t iova, uint64_t flags);
/* 0x30A */ long  dev_domain_unmap(cap_t domain, uint64_t iova);
/* 0x30B */ cap_t dev_irq_create_msi(cap_t irq_control, uint64_t function, uint32_t cpu,
                                     uint32_t count);
/* 0x30C */ cap_t dev_memory_create(cap_t device_memory, uint64_t base, size_t size,
                                    enum cache_mode cache);
/* 0x30D */ long  dev_irq_move(cap_t irq, uint32_t cpu);
/* 0x30E */ long  dev_irq_move_done(cap_t irq);
/* 0x30F */ cap_t dev_irq_create_gsi(cap_t irq_control, uint32_t gsi, uint32_t cpu,
                                     uint64_t flags);
/* 0x310 */ long  dev_domain_flush(cap_t domain);
/* 0x311 */ cap_t    dev_ioport_derive(cap_t port, uint32_t offset, uint32_t count,
                                       uint8_t rights);
/* 0x312 */ uint32_t dev_ioport_read(cap_t port, uint32_t offset, uint8_t width);
/* 0x313 */ long     dev_ioport_write(cap_t port, uint32_t offset, uint8_t width,
                                      uint32_t value);
```

- `dev_irq_bind` with a `notification` of 0 unbinds. With a `badge` of 0 the call uses the
  notification capability's badge, or, if it has none, one bit per vector starting at bit 0. A
  handler with several vectors (a multi-message MSI) needs a badge of exactly that many bits in a
  row (`-InvalidArgument` otherwise), and vector i signals the i-th lowest of them.
- `dev_mmio_map` with a `length` of 0 maps to the end of the region.
- `dev_dma_alloc` writes the address of each page of the buffer to `segments`, up to
  `max_segments` (32 at most), and returns the first page's physical address in RDI. With a
  `domain` (0 for none), the buffer is also mapped into that DMA domain, and the addresses are
  IOVAs there, which is what a device behind an IOMMU needs.
- The root task gets the IOMMU, IrqControl and DeviceMemory capabilities in its boot information (below). The
  `dev_domain_*` calls need `RIGHT_MANAGE` on the IOMMU capability, and attach and
  detach need it on the domain as well. A `function` is
  `segment << 16 | bus << 8 | device << 3 | function`. An IOMMU must cover it (`-NotFound`
  otherwise), but the kernel doesn't check that the function exists: finding devices is the
  user-space PCI driver's job.
- `dev_domain_create` takes `flags`: bit 0 makes a first-stage domain, with tables in the CPU's own
  format and IOVAs below 2^47 (`-NotImplemented` where the IOMMU has none). On AMD-Vi only those
  take PASIDs. Any other bit gets `-InvalidFlags`.
- `dev_domain_attach` takes `flags`:
    - Bit 0: the function caches translations (ATS). Bits 8 to 12 hold the Invalidate Queue Depth
      from its ATS capability (0 means 32). Every unmap and detach then also invalidates the
      function's own cache before returning, PASID by PASID for tagged attachments. Every attachment
      of a function has to agree on bit 0 (`-InvalidState` otherwise).
    - Bit 1: attach only the requests tagged with `pasid`, which runs from 1 up to the IOMMU's limit (`-InvalidArgument`
      outside it). Without bit 1, `pasid` is ignored and the untagged requests are
      attached. `dev_domain_detach` takes the same bit and `pasid`.
    - Bit 2: nested translation. The function's own first-stage tables, rooted at the page-aligned
      IOVA `first_stage_root` in the domain, translate first, and the domain translates what they say.
      The domain has to be a second-stage one (`-InvalidArgument`). Call `dev_domain_flush` after
      changing the tables. On AMD-Vi the root is the guest's GCR3 table, bits 16 and 17 hold its
      levels (GLX, at most what the units take), bit 18 sends the untagged requests through the
      guest's PASID 0 too (GIoV), and the attach has to be the untagged one; these bits without bit 2
      get `-InvalidFlags`, and on VT-d `-InvalidArgument`.

  Any other bit gets `-InvalidFlags`. `user::sys::dev::domain_attach` also checks
  `queue_depth <= 31` and `gcr3_levels <= 3` before packing flags (`-InvalidArgument` otherwise). An
  IOMMU without what a bit asks for (device IOTLBs, PASIDs, nesting) gets `-NotImplemented`, and so
  does ATS with nesting on AMD-Vi. See [devices.md](devices.md) for which hardware has what.
- `dev_domain_flush` needs `RIGHT_WRITE` on the domain. It returns once no IOTLB, and no function's
  own cache, holds a translation of the domain from before the call.
- `dev_domain_map` needs `RIGHT_WRITE` on the domain and `RIGHT_READ` and `RIGHT_MANAGE` on the VM
  object, plus `RIGHT_WRITE` on the object when bit 0 of `flags` makes the mapping writable for
  the device. `iova` must be aligned to the object's page size. The frames stay pinned until
  `dev_domain_unmap` or until the domain goes, and `dev_domain_unmap` returns only once no IOTLB
  holds them.
- `dev_irq_create_msi` needs `RIGHT_MANAGE` on IrqControl. It returns an IrqHandler, with every
  right a driver uses, for the `count` MSI messages that `function` sends to CPU `cpu`. The CPU
  must be online and below the boot information's `cpu_count` (`-InvalidArgument` otherwise).
  `count` is a power of two up to 32, and 0 means 1. Above 1, the driver sets the function's
  Multiple Message Enable to log2(`count`) itself, within its Multiple Message Capable. MSI-X uses
  one handler with one message per table entry. RDI comes back with the message to program into
  the function: the address in bits 0 to 31 (MSI addresses are below 4 GiB) and the data of
  message 0 in bits 32 to 63. The function sends message i with i in the low bits of the data.
- Each MSI handler gets a block of vectors on its CPU, aligned to `count`. Vectors 0x40 to 0xBF
  belong to each CPU separately, 128 per CPU, and `-OutOfMemory` means the CPU has no free block
  that size. With interrupt remapping, the message points at IOMMU entries that only `function`
  can raise (`-NotFound` if no IOMMU covers it). Without it, the message names the CPU and vector
  directly, and a CPU whose APIC ID is above 255 can't be named (`-NotImplemented`), unless the
  hypervisor offers KVM's extended destination ID, which reaches 32767. Bind the
  handler before you turn MSI on. Deleting it blocks its interrupts and frees its vectors.
- `dev_irq_move` needs `RIGHT_MANAGE` on an MSI handler and moves its interrupts to CPU `cpu`.
  RDI comes back with the message, in the same format as `dev_irq_create_msi`. With interrupt
  remapping the message doesn't change, since the kernel updates the IOMMU entries instead, and
  the move is complete. Without it the message is new and you have to write it into the function.
  Until the move is done, the handler takes interrupts on both the old and the new message, so
  none get lost. It's done with the first interrupt that comes in through the new message, which
  shows the function has it, or when you call `dev_irq_move_done`, whichever comes first. Mask the
  function's interrupts while you write it, if the function can (an MSI-X entry mask, or
  per-vector MSI masking): a half-written message reaches neither CPU. The old vectors are freed
  once nothing is pending on them at the old CPU.
- `dev_irq_move` fails with `-InvalidArgument` for a CPU that isn't online, `-InvalidState` while
  an earlier move isn't done yet, `-NotImplemented` for a handler that isn't an MSI's or a CPU the
  plain format can't name, and `-OutOfMemory` when the CPU has no free block of vectors.
  `dev_irq_move_done` does nothing if no move is waiting.
- `dev_irq_create_gsi` needs `RIGHT_MANAGE` on IrqControl. It returns an IrqHandler for I/O APIC pin
  `gsi`, for a function's INTx line: bit 0 of `flags` says level-triggered, bit 1 active low, as
  ACPI's `_PRT` describes the line. The first handler on a pin routes it to CPU `cpu`. Later ones
  join the line, as INTx lines are shared, and get `-InvalidArgument` if their flags differ, or
  `-SecurityViolation` for a pin the kernel keeps. A level-triggered pin stays masked after an
  interrupt until every bound handler on it has called `dev_irq_ack`. `-OutOfMemory` means no line
  or vector is free (32 pins at most).
- `dev_memory_create` needs `RIGHT_MANAGE` on DeviceMemory. It returns an Mmio capability, with
  every right a driver uses, for `size` bytes of registers at physical address `base`. Both must
  be page aligned (`-InvalidAlignment`). It refuses usable RAM, bootloader-reclaimable/kernel/bad
  memory, the interrupt range `0xFEE00000` to `0xFEEFFFFF`, and registers the kernel drives itself
  (IOAPICs, IOMMUs, HPET, local APIC, ECAM windows) with `-SecurityViolation`, and addresses the
  CPU can't reach with `-OutOfBounds`. ACPI reclaimable and ACPI NVS regions are permitted so the
  user-space ACPI service can map firmware tables and NVS operation regions.
- `dev_ioport_derive` needs `RIGHT_MINT` on an `IoPort` capability. It returns a new `IoPort`
  capability for `[base + offset, base + offset + count)` with rights masked by `rights`
  (attenuated against the parent's rights). `count` must be non-zero and fit within the parent
  range (`-OutOfBounds`), and the derived range may not overlap kernel-owned ports (`0x20`–`0x21`,
  `0xA0`–`0xA1`, `-SecurityViolation`).
- `dev_ioport_read` and `dev_ioport_write` need `RIGHT_READ` and `RIGHT_WRITE` respectively on an
  `IoPort` capability. `width` must be 1, 2, or 4 (`-InvalidArgument`), `offset + width` must fit
  within the capability's port count (`-OutOfBounds`), and the accessed ports may not overlap
  kernel-owned ports (`-SecurityViolation`). For `dev_ioport_write`, bits above `width * 8` in
  `value` must be zero (`-InvalidArgument`). The user library also provides typed
  `ioport_read<T>()` and `ioport_write<T>()` templates for `uint8_t`, `uint16_t`, and `uint32_t`.

### The root task's boot information

When the root task starts, RDI points at read-only pages that no other process gets:

```c
struct boot_info {               // 104 bytes, at a page boundary (BootInfo v5)
  uint64_t magic;                // 0x4F464E49544F4F42, "BOOTINFO"
  uint32_t version;              // 5
  uint32_t size;                 // of all of it, the pieces below included
  cap_t    iommu;                // dev_domain_*; 0 without an IOMMU that translates DMA
  cap_t    irq_control;          // dev_irq_create_msi, dev_irq_create_gsi
  cap_t    device_memory;        // dev_memory_create
  uint32_t cpu_count;            // CPUs are 0 to this
  uint32_t pci_config_count;     // how many pieces there are
  uint32_t pci_config_offset;    // where they start, from the start of this
  cap_t    initrd;               // read-only SharedVmObject capability, or 0 if absent
  cap_t    io_port;              // root IoPort [0, 65536) (DriverFull)
  uint64_t initrd_size;          // exact byte length of the archive
  uint64_t rsdp_phys;            // physical address of ACPI RSDP, or 0 if absent
  struct framebuffer {           // 40 bytes, inline framebuffer descriptor
    cap_t    mmio;               // WriteCombining MmioRegion capability, or 0 if absent
    uint32_t page_offset;        // byte offset from aligned MMIO base to pixel (0, 0)
    uint32_t mapped_bytes;       // page-aligned total size of the MmioRegion
    uint32_t width;
    uint32_t height;
    uint32_t pitch;              // bytes per scanline
    uint16_t bpp;                // bits per pixel (16, 24, or 32)
    uint8_t  red_mask_size;
    uint8_t  red_mask_shift;
    uint8_t  green_mask_size;
    uint8_t  green_mask_shift;
    uint8_t  blue_mask_size;
    uint8_t  blue_mask_shift;
    uint16_t edid_width_mm;      // physical panel width in mm (from EDID), or 0
    uint16_t edid_height_mm;     // physical panel height in mm (from EDID), or 0
    uint8_t  rotation;           // 0=0°, 1=90°, 2=180°, 3=270°
    uint8_t  reserved[3];
  } framebuffer;
};

struct pci_config {              // 24 bytes, pci_config_count of them in a row
  cap_t    mmio;                 // the piece of an ECAM window, uncached
  uint16_t segment;
  uint8_t  start_bus;            // the window's first bus
  uint8_t  end_bus;              // the window's last bus
  uint64_t offset;               // where in the window the piece starts
  uint64_t bytes;
};
```

The hardware capabilities (`iommu`, `irq_control`, `device_memory`, `io_port`) and ECAM `mmio` caps carry `DriverFull`
(`Read`, `Write`, `Mint`, `Revoke`, `Manage`). `framebuffer.mmio` carries `Read | Write | Mint | Revoke`
over a `WriteCombining` `MmioRegion` (or `0` when no usable RGB framebuffer was provided). `initrd`
carries `Read | Mint | Revoke` (or `0` when no `initrd` module was provided, with `initrd_size == 0`).

The pieces are PCI configuration space: the ECAM windows from the MCFG table, whole or split
around PCI functions the kernel keeps for itself. (An AMD-Vi unit is a PCI function, and anyone
who could write its configuration space could move its registers or turn it off.) `size` covers
all the pieces, however many there are.

Function `bus:device.function` is the 4 KiB at `(bus - start_bus) << 20 | device << 15 |
function << 12` in its window, inside whichever piece covers that offset. A function no piece
covers belongs to the kernel. `dev_mmio_derive` cuts a function's 4 KiB out for its driver.

## Processes (family `0x4`)

```c
/* 0x400 */ cap_t proc_create(const char* name, size_t name_len, cap_t parent);
/* 0x401 */ cap_t proc_fork(const char* name, size_t name_len, void* entry, uint64_t arg);
/* 0x402 */ long  proc_exit(cap_t process, int status);
/* 0x403 */ pid_t proc_wait(cap_t process, pid_t child, uint64_t timeout_ns, int* status);
/* 0x404 */ pid_t proc_id(cap_t process);
/* 0x405 */ cap_t proc_grant(cap_t process, cap_t cap, uint8_t rights_mask, uint64_t badge);
/* 0x406 */ cap_t proc_fork_here(const char* name, size_t name_len);
```

- Names longer than 23 bytes are cut short.
- `proc_fork` starts the child's only thread at `entry`, with `arg` in RDI and an empty CSpace.
- `proc_wait` waits up to `timeout_ns` (with no limit if 0) for `child`, or for any child with ~0.
  It writes the exit status to `status` unless that is `NULL`, and returns the child's ID.
- `proc_id` returns the calling process's ID when `process` is 0, or the ID of `process` (requiring `Read`).
- `proc_grant` copies `cap` from the caller's CSpace into the process's, minted with `badge`
  unless that is 0, and returns its ID there.
- `proc_fork_here` returns twice. The caller gets a capability to the child, with the child's ID
  in RDI. In the child, whose only thread carries on from the call, it returns 0 with 0 in RDI
  and every other register unchanged. The child gets copies of the caller's memory, its CSpace (under the same IDs), and
  the calling thread's IPC buffer, FPU state, FS and GS bases and PKRU.
- If the caller can't be given the child's capability, the child is ended and the call fails.

## Threads (family `0x5`)

```c
/* 0x500 */ cap_t thread_spawn(cap_t process, const char* name, size_t name_len, void* entry,
                               uint64_t arg);
/* 0x501 */ long  thread_exit(cap_t thread);
/* 0x502 */ long  thread_configure(cap_t thread_or_process, cap_t notification,
                                   cap_t fault_endpoint, uint64_t fault_badge);
/* 0x503 */ long  thread_yield(void);
/* 0x504 */ long  thread_set_priority(cap_t thread, uint32_t priority);
/* 0x505 */ tid_t thread_id(void);
/* 0x506 */ long  thread_stats(cap_t thread, struct thread_stats* out);
/* 0x507 */ uint32_t thread_cpus(void);
```

- `thread_spawn` starts the thread at `entry` with `arg` in RDI. Names are cut short as for
  processes. The thread gets a stack and nothing else: no thread-local storage and no IPC buffer
  until its own code sets them up, which the runtime's `rt::Thread` does.
- `thread_exit` with 0 ends the calling thread and doesn't return. Given another thread, it ends
  that thread the next time it heads back to ring 3, and interrupts it at once if it is running in
  ring 3 on another CPU.
- `thread_configure` binds `notification` to the thread unless it is 0, and sends the thread's
  faults to `fault_endpoint` with `fault_badge` (nowhere if 0). A `thread_or_process` of 0 is the
  calling thread. Given a process, it sets where the faults of the threads it starts from now on
  go, and `notification` must be 0.
- `thread_set_priority` sets the base priority of `thread` (0 for the calling thread) to `Background` (1), `Normal` (2),
  `High` (3), or `RealTime` (4). Setting another thread's priority requires `Manage`. Any boost the thread currently
  holds from priority inheritance stays in effect until it drops the lock.
- `thread_cpus` returns how many CPUs are online. The user test runner starts one thread per CPU
  for `KTEST_ALL_CPUS` from it.

### Faults

A fault the kernel can't resolve (an access to memory that isn't there, an invalid instruction, a
`#GP`, and so on) goes to the faulting thread's fault endpoint as a call, with the badge from
`thread_configure`. The thread waits for the answer.

| Word | Page fault, label `0xFA01`                                    | Other exception, label `0xFA02` |
|------|---------------------------------------------------------------|---------------------------------|
| 0    | the address                                                   | the vector                      |
| 1    | the access: `ACCESS_READ`, `ACCESS_WRITE` or `ACCESS_EXECUTE` | the error code                  |
| 2    | where the thread was (RIP)                                    | the same                        |
| 3    | the thread's ID                                               | the same                        |

- An answer sends the thread back to try the instruction again, so fix what made it fault first:
  map the memory with `mem_allocate` and a hint, say. Answer with an empty message. A capability
  in the answer counts as a refusal.
- To end the process instead, answer with an error in the tag's status, or don't answer at all:
  receive the next message, or delete the saved reply. The process then ends with status -1, as it
  would without a handler.
- Ending the process, or just the thread, while it waits works too: the thread stops waiting, and
  a late answer gets `-NotFound`.
- Label `0xFA03` (a capability fault) is reserved. Nothing sends it yet.

## Time (family `0x6`)

```c
/* 0x600 */ uint64_t time_now(void);
/* 0x601 */ long     time_sleep(uint64_t ns, uint64_t slack_ns, uint64_t flags);
```

- `time_now` returns nanoseconds since boot.
- `time_sleep` sleeps for `ns` nanoseconds, or, with bit 0 of `flags` set, until `ns`
  nanoseconds after boot. It may oversleep by up to `slack_ns` if that saves an interrupt. It
  returns `-WouldBlock` if the sleep was cut short.

## Architecture (family `0x7`)

```c
/* 0x700 */ long arch_set_fs_base(void* base);
/* 0x701 */ long arch_get_fs_base(void);
/* 0x702 */ long arch_set_gs_base(void* base);
/* 0x703 */ long arch_get_gs_base(void);
/* 0x704 */ long arch_enable_amx(void);
```

- A base is a user address or `NULL`.
- `arch_get_fs_base` and `arch_get_gs_base` return `0` in RAX and the base address in RDI (so a
  negative user/garbage error can't alias an address). The `user::sys::arch` wrappers unpack RDI into
  `Result<void*>`.
- `arch_enable_amx` returns `-NotImplemented` on a CPU without AMX.

## Debugging (family `0x8`)

```c
/* 0x800 */ long debug_log(const char* text, size_t len);
```

- `debug_log` writes up to 512 bytes of `text` to the kernel log as one line, stripping any
  trailing `\n` and replacing non-printable ASCII bytes (other than `\t`) with `?`. The line's
  prefix shares that 512-byte buffer, so long text gets cut a little before 512 bytes.

## Errors

A failed call returns one of these codes, negated.

| Error                         | Code     | Usually means                                                                 |
|-------------------------------|----------|-------------------------------------------------------------------------------|
| `NotImplemented`              | `0x1001` | No such call, or nothing behind it yet                                        |
| `InvalidState`                | `0x1002` | Not now: no IPC context, a process that is exiting, a cleared CSpace          |
| `InvalidFlags`                | `0x1003` | A flag or right the call does not know                                        |
| `InvalidArgument`             | `0x1004` | A bad value, a capability of the wrong type, or an address outside user space |
| `Timeout`                     | `0x1005` | Waited as long as asked                                                       |
| `NotFound`                    | `0x1006` | An empty, stale or revoked capability, or no such child                       |
| `OutOfMemory`                 | `0x2001` | The kernel has no memory for it                                               |
| `OutOfBounds`                 | `0x2002` | Past the end of an object or region                                           |
| `InvalidAlignment`            | `0x2003` | An address or size that is not aligned the way it has to be                   |
| `AlreadyMapped`               | `0x2004` | Something is mapped at the hint already                                       |
| `NotMapped`                   | `0x2005` | Nothing is mapped there                                                       |
| `StackOverflow`               | `0x2006` | A stack that cannot grow any further                                          |
| `MemoryProtectionFault`       | `0x2008` | User memory the kernel could not read or write                                |
| `QuotaExceeded`               | `0x2009` | More than the caller's quota has room for                                     |
| `DeadlockDetected`            | `0x3002` | Self-deadlock detected (e.g. a user thread joining itself)                    |
| `WouldBlock`                  | `0x3003` | A call that does not wait would have had to                                   |
| `SecurityViolation`           | `0x4001` | A badge that may not be changed, or memory a driver may not map               |
| `AccessDenied`                | `0x4002` | A capability without the rights the call takes                                |
| `PrivilegeEscalationDetected` | `0x4004` | Asked for rights the source does not have                                     |

## Inside the kernel

### Getting in

How a call enters depends on the CPU.

Without FRED, `SYSCALL` jumps to the address in IA32_LSTAR with interrupts off, but still on the
user's stack and with the user's GS. The entry swaps GS, switches to the thread's kernel stack, and
saves the registers in the same layout an interrupt from ring 3 leaves. From there on, a system
call looks just like an interrupt to the rest of the kernel. An NMI that arrives before the swap
fixes GS by itself and runs on its own stack.

With FRED, `SYSCALL` is an event like any other. It arrives through the interrupt entry, which hands
it to the same `core::syscall::handle()`.

On the way in, `SYSCALL` clears every flag that would change how kernel code runs: TF would
single-step it, IF would let an interrupt in before there's a kernel stack, DF would run string
instructions backwards, AC would turn SMAP off, and NT would make the return fault. The saved
registers are then zeroed, so no value user code chose is lying around for the CPU to speculate
with. Handlers read their arguments from the saved frame.

### Finding the handler

The handlers sit in one table, with a range for each family. The family and function are
bounds-checked, but the CPU may guess past a branch, and the number is whatever user code put in
RAX. A wrong guess could load a "handler" from anywhere and jump there, if only speculatively. So
the index is also clamped with arithmetic (`clamp_index()` in `dispatch.cpp`), which the CPU can't
guess past.

### Doing the work

Every object a call creates is charged to the caller's process tree quota (see
[memory.md](memory.md)). User memory is read and written through the caller's address space, page
by page, never through raw pointers. Calls with several arguments check them all first (`first_error()`), so a call with
one bad argument fails before it has changed anything.

Messages with more than six words go through the thread's IPC buffer. The kernel copies what a
message needs from the user's buffer into a kernel one before the send, and back after the
receive. IPC itself only ever touches kernel memory.

### Getting out

The way back is `SYSRET` almost always, and `IRET` where `SYSRET` can't be used (and always under
FRED, where `SYSRET` isn't allowed). Before leaving, the scheduler gets its say, as on the way out
of any interrupt.

`SYSRET` has two traps:

- It returns to whatever address is in RCX. If that address isn't canonical, Intel CPUs fault in
  ring 0, with the user's GS already loaded. User code can't map the last page of the lower half,
  so a `SYSCALL` can never leave from there. If a bad return address shows up anyway, it's a
  kernel bug, and the thread gets the `#GP` it would have had on AMD.
- The selector base in IA32_STAR carries RPL 3. Intel forces RPL 3 anyway, but AMD takes SS from
  the base as it is. With RPL 0, user code would run fine until its first interrupt, whose `IRET`
  back would refuse that SS with a `#GP` in ring 0. That's also why the GDT puts user data before
  user code: `SYSRET` loads SS from the entry after its base and CS from the one after that.

`SYSCALL` from 32-bit code goes to a separate entry on AMD. Erebus has no 32-bit user code, so that
entry just returns `-NotImplemented` without touching the stack or GS.

### Where to find it

| File                                      | What's in it                                     |
|-------------------------------------------|--------------------------------------------------|
| `kernel/include/core/syscall/abi.hpp`     | numbers, registers, `BootInfo`                   |
| `kernel/include/core/syscall/syscall.hpp` | `handle()`                                       |
| `kernel/src/core/syscall/dispatch.cpp`    | the handler table                                |
| `kernel/src/core/syscall/common.hpp`      | argument checks, user copies, the caller's quota |
| `kernel/src/hal/syscall.cpp`              | the `SYSCALL` entry and `SYSRET`                 |
| `user/libs/libsys/include/sys/syscalls.hpp` | the user-side wrappers                          |
