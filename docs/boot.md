# Boot

This page follows the kernel from the moment the bootloader jumps to it until the first user
program runs. Along the way it covers a few small pieces that boot sets up and everything else
relies on: patched calls, ACPI tables, random numbers and the serial console.

## From the bootloader to the idle loop

Erebus boots with Limine. By the time the kernel runs, Limine has loaded it at a random address (KASLR is on in
`misc/limine.conf`), set up page tables with a direct map of physical memory, woken
the other CPUs and parked them, and answered the kernel's requests for the memory map, the ACPI
tables and the boot modules.

```text
  _start                          on the bootloader's stack
    boot::validate()              stop unless Limine answered every required request
    percpu::early_initialize()    the BSP's per-CPU area, GDT and GS base
    hw::initialize()              CPU features
    crypto::random::initialize()  seed the random generator
    acpi::early_initialize()      find the ACPI tables and check SPCR for the console
    memory::initialize()          PMM, heap, VMM; switch to the kernel's page tables
    SystemClock::initialize()     pick and calibrate a clock
    apply_patches()               point static calls at the best code for this CPU
    hw::patch_static_calls()      vendor-specific TSC serialization (Intel LFENCE)
    vmm::patch_static_calls()     4-level vs 5-level page-table walks
    SystemClock::patch_static_calls()  direct clock read path
    random::patch_static_calls()  dispatch hardware RNG if usable
    allocate a stack, jump to kmain
  kmain                           on the kernel's own stack
    smp::initialize()             interrupts, timers, start the other CPUs
    pci::initialize()             map ECAM windows
    iommu::initialize()           lock down DMA and interrupts before any driver exists
    reaper, workqueues, IPC, memory daemons, processes
    start_root_task()             the first boot module, in ring 3
    enter_idle_loop()
```

The order matters in a few places:

- `boot::validate()` comes first, so the rest of the kernel can use Limine's answers without
  checking each one.
- The random generator is seeded before memory, because address spaces place their mappings at
  random offsets.
- Static calls are patched once, on the BSP, before the other CPUs start. Until then every static
  call runs its default version.
- The IOMMU is up before any device gets DMA or an interrupt. Its only need from PCI is
  configuration space, which is why `pci::initialize()` does nothing else.
- `_start` never returns. It switches to a fresh stack and jumps to `kmain`, so nothing can be added
  after that jump.

## The root task

`start_root_task()` loads the first boot module (`user.elf`) into a new process under process 0
and starts it in ring 3. When a second boot module (`initrd.tar`, packed at build time from
`add_initrd_elf()` targets by `cmake/scripts/make_initrd.py` and listed in `misc/limine.conf`) is
present and non-empty, `make_initrd_vmo()` copies its bytes into a `SharedVmObject` (`Read | Mint
| Revoke`) so user space can map the archive directly without reading Limine memory.

The root task is the only process that gets something straight from the kernel: a read-only
`BootInfo` v5 page with the capabilities to drive hardware (`IrqControl`, `DeviceMemory`,
`IommuControl`, `IoPort`), the PCI configuration space the kernel doesn't keep, `rsdp_phys`,
`initrd`/`initrd_size`, and—when Limine provides a valid RGB framebuffer—a `WriteCombining`
`MmioRegion` capability plus geometry, pixel masks, EDID physical panel dimensions, and upright
rotation in `framebuffer`. Its address comes in RDI. The layout is in [syscalls.md](syscalls.md), and
what the root task does with it is in [user-runtime.md](user-runtime.md). Every other process gets
only what its parent hands down.

In a normal boot the kernel detaches the root task (`Process::detach()`): nobody waits for it, so
it's freed as soon as it ends instead of staying a zombie. The test kernel waits for it instead,
since the user test image's exit status says how its tests went.

## Static calls

Some functions have several implementations, and the best one depends on the CPU: how to idle, how
to spin, how to save FPU state. Calling through a function pointer would work, but every call
would be an indirect branch, which is slower and a target for speculation attacks.

A static call looks like an ordinary function. Behind it sits an 8-byte trampoline: a `jmp` to the
default implementation, padded with `int3`. At boot, `StaticCallPatcher::apply_patches()` rewrites
declarative CPU-feature alternatives on the BSP before APs start, turning disabled sites into a
plain `ret`. Subsystems whose implementation depends on runtime hardware or vendor discovery
(`hw`, `memory::vmm`, `crypto::random`, `SystemClock`, `Lapic`, `iommu`, `vtd`, `amd`) also patch
their call sites with `StaticCallPatcher::patch()`, `update()`, or `disable()`. Every call stays a
direct call plus a direct jump. Every default target must execute safely on the `x86-64-v2`
baseline without `#UD` or `#GP`; post-v2 instructions are only dispatched once CPUID or MSRs confirm
hardware support.

```cpp
// In a header:
DECLARE_STATIC_CALL(void, cpu_relax_impl, std::uint32_t, std::uint64_t);

// In exactly one source file:
DEFINE_STATIC_CALL(cpu_relax_impl, pause);
REGISTER_STATIC_CALL_ALT(cpu_relax_impl, tpause, Feature::WAITPKG);
```

An alternative lists up to four CPU features it needs, or needs absent (`!Feature::HYPERVISOR`
means "not in a VM"). Among those that fit, the highest priority wins.

Each trampoline is rewritten with one aligned 8-byte store, so code already running through it (an interrupt handler,
say) jumps to either the old or the new target, never to half of each. For
that, a trampoline must not cross an 8-byte boundary. Trampolines get sections named like C
identifiers because lld never folds those: with `--icf`, two trampolines that jump to the same
function would otherwise be merged into one.

## ACPI tables

The kernel links uACPI in barebones mode (`UACPI_BAREBONES_MODE`) only to find and map ACPI tables
(MADT, SRAT, SLIT, HMAT, FADT, HPET, MCFG, SPCR, DMAR, IVRS). Full AML evaluation, namespace
initialization, events, and power management run in the user-space `acpi` service (`user/acpi/`,
linking `uacpi::user`).

Firmware tables are input like any other: lengths can be wrong and entries cut short. The types in
`drivers/acpi/table.hpp` never hand out a pointer past the end of a table. Walking subtables stops
at the first entry that doesn't fit, so a bad entry hides the rest of the table instead of sending
the reader into memory that isn't part of it. `entry_as<T>()` returns null for an entry too short
to be a `T`.

A `Table` holds a reference to the table it maps. Pointers into it are only good while the `Table`
lives.

## Random numbers

The kernel needs unpredictable numbers for address space randomization and, later, keys.

```text
  hardware RNG, timing jitter, boot data
        |
        v
  BLAKE2b entropy pool
        |  reseeds every minute
        v
  base ChaCha20 generator
        |  hands each CPU a key
        v
  per-CPU ChaCha20 generator  -->  random::fill(), random::below()
```

Each CPU has its own generator, so the common case takes no lock. When the base generator is
reseeded, every CPU picks up the new key on its next request.

The generators use fast key erasure: each refill turns the key into a block of keystream, the
first half becomes the next key and the second half is output, wiped as soon as it's handed out.
Someone who reads the generator's memory later learns nothing about what it produced before.

Hardware RNG output (`RDSEED` or `RDRAND`, dispatched through the `fill_hardware_entropy` static
call patched by `random::patch_static_calls()`, defaulting to a no-op on CPUs without a usable RNG)
is checked before it's trusted. Some CPUs report success while returning a constant (several AMD
families return all ones after a suspend, and some microcode returned zero), so a source that gives
all zeros, all ones, or the same 64-bit word twice in eight reads is rejected. Without a hardware
RNG the seed rests on timing jitter and boot data alone, which may be guessable, and
`has_hardware_seed()` says so.

`add_entropy()` accepts anything. Input an attacker knows or even chooses can't make the output
worse, since the hash can't lose entropy that's already in the pool.

The portable primitives (`Blake2b`, `chacha20`, `ChaChaRng`, `secure_zero()`,
`equal_constant_time()`) live in `common/crypto/include/crypto/` (`erebus::kcrypto` /
`erebus::ucrypto`) under `KLIB_NAMESPACE::crypto`. `ChaCha20` dispatches through `common/simd`
helpers when 128-bit SIMD is enabled in user space (using SSSE3/AVX-512 rotations where available)
and falls back to scalar GPR in `-mgeneral-regs-only` kernel builds. `kernel/crypto/` holds only
the hardware RNG validation,
`fill_hardware_entropy` static-call dispatch, entropy pool locking, and per-CPU CSPRNG state.

## The serial console

The kernel log goes to a 16550-compatible serial port, polled. `acpi::early_initialize()` checks
the SPCR table (revisions 1–4 for 16550-compatible PMIO ports) and switches the console to the
firmware's base port and baud rate when valid, otherwise keeping COM1 (`0x3F8`). A console must
never be able to hang the kernel. The driver remembers how much room the transmit FIFO has, so it
only checks the line status once per FIFO-full of bytes. If the UART stops draining (no hardware, a
stuck line, flow control nobody honours), it gives up after a bounded wait and drops output until
the transmitter comes back.

## C++ without a runtime

The kernel is freestanding C++: no exceptions, no RTTI, no global constructors, no virtual
functions. `glue/cxxabi.cpp` provides the few runtime hooks the compiler still expects (`atexit()` that does nothing,
`std::terminate()` that panics).

## Things that bite

- Don't add code after `execute_on_new_stack()` in `_start`. It never runs.
- Until `apply_patches()` has run, static calls use their defaults, so early code must work with
  those.
- A pointer into an ACPI table dies with the `Table` it came from.
- A ChaCha20 key and nonce give 256 GiB of keystream. Asking for more repeats it.
- `ChaChaRng` wipes its key and buffer on destruction; static globals that outlive teardown use
  `[[clang::no_destroy]]`. Call `wipe()` explicitly if you want to clear a live instance early.

## Where to find it

| File                                                                       | What's in it                                    |
|----------------------------------------------------------------------------|-------------------------------------------------|
| `kernel/src/main.cpp`                                                      | `_start`, `kmain`, the root task                |
| `kernel/include/boot/boot.hpp`                                             | Limine requests and `validate()`                |
| `kernel/include/patch/static_call.hpp`, `kernel/src/patch/static_call.cpp` | static calls                                    |
| `kernel/include/drivers/acpi/table.hpp`, `kernel/src/drivers/acpi.cpp`     | safe ACPI table access and SPCR setup           |
| `kernel/include/crypto/random.hpp`, `kernel/src/crypto/random.cpp`         | the kernel CSPRNG and hardware RNG dispatch     |
| `common/crypto/include/crypto/chacha20.hpp`, `blake2b.hpp`, `bytes.hpp`    | portable primitives shared with user space      |
| `kernel/include/drivers/uart.hpp`                                          | the serial port                                 |
| `kernel/src/glue/`                                                         | C++ runtime and uACPI hooks                     |
| `cmake/scripts/make_initrd.py`                                             | packs `initrd.tar` for the second Limine module |
| `misc/limine.conf`                                                         | bootloader configuration                        |
