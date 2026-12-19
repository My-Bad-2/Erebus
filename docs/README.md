# Erebus documentation

Erebus is a 64-bit x86 kernel written in freestanding C++. It's a semi-microkernel: the kernel
keeps scheduling, memory, IPC and the few hardware jobs that can't be trusted to anyone else, and
drivers and services run in user space, talking to each other through capabilities and messages.

These pages explain how each part works and why it's built the way it is. The code itself only
carries short comments where something would otherwise surprise you, and those point back here.

## Where to start

If you're new, read them roughly in this order. Each page stands on its own, so skip whatever you
don't need.

1. [Boot](boot.md): what happens from the bootloader to the first user program.
2. [Memory](memory.md): physical pages, the kernel heap, address spaces and page faults.
3. [Scheduler](scheduler.md): threads, how a CPU picks the next one, and deferred work.
4. [Synchronization](synchronization.md): spinlocks, mutexes, wait queues and RCU.
5. [Capabilities and IPC](capabilities-and-ipc.md): how programs get access to things and talk.
6. [System calls](syscalls.md): the reference for every call, and how a call gets in and out.

## The rest

| Page | What it covers |
|---|---|
| [CPUs and interrupts](cpus-and-interrupts.md) | starting CPUs, per-CPU data, IPIs, interrupt vectors, FPU, entering user mode |
| [Time and timers](timers.md) | the clock and per-CPU timers |
| [Devices](devices.md) | PCI, ACPI, the IOMMU, and the capabilities user-space drivers work with |
| [Processes](processes.md) | the process tree, exit and wait, fork, loading ELF files |
| [Data structures](data-structures.md) | shared (`common/containers`, `klib`/`ulib`) and kernel containers and when to use which |
| [klib](klib.md) | `common/` subprojects (`api`, `base`, `libc`, `simd`, `containers`, `crypto`, `format`) |
| [User space](user-runtime.md) | static libraries, syscalls, runtime, dynamic registry, `initrd` launcher, core services & block stack |
| [VFS](vfs.md) | virtual filesystem control/data planes, `libvfs-server`, `TmpFs`, `DevTmpFs`, `Namespace`, and `IoRing` I/O |

## The big picture

```text
  user space    root task -> PCI, ACPI, FB, blk_mgr & VFS services -> drivers (`ramdisk`, `ahci`, `nvme`), servers
                    |  capabilities, messages, shared memory
  ------------------+-------------------------------------------------------------
  kernel        system calls -> capabilities and IPC -> processes
                scheduler, synchronization, timers
                memory: PMM -> heap -> VMM
                CPUs and interrupts, IOMMU, minimal PCI, ACPI tables
  ------------------+-------------------------------------------------------------
  hardware      CPUs, local APICs, I/O APICs, IOMMU, devices
```

## Conventions you'll see everywhere

- Errors are values. Functions that can fail return `std::expected<T, Error>`, and nothing throws.
- No exceptions, RTTI, global constructors or virtual functions in the kernel.
- Per-CPU data lives in each CPU's `PerCpu`, per-node data in `PerNumaNode`. See
  [cpus-and-interrupts.md](cpus-and-interrupts.md).
- Readers that run everywhere at once (interrupt lookup, capability lookup, page faults) take no
  lock and use RCU instead. See [synchronization.md](synchronization.md).
- Generic kernel and user code target the `x86-64-v2` baseline across Intel and AMD. Newer
  CPU and IOMMU features are detected at boot and dispatched through `StaticCall`
  (`kernel/include/patch/static_call.hpp`) with valid `x86-64-v2` fallbacks.
- Each page ends with a "Things that bite" list of the mistakes that are easy to make, and a table
  of where the code is.

## Building and testing

`CMakePresets.json` configures `release` into `build/` and `debug` into `build-debug/`. Common
targets from `build/`:

- `ninja -C build os_iso test_iso` builds the bootable kernel and test ISOs.
- `ninja -C build qemu_nvme` and `ninja -C build qemu_sata` boot `erebus.iso` in QEMU with a raw NVMe
  or SATA (AHCI) disk image attached (sized by `EREBUS_QEMU_DISK_SIZE`, default `1M`).
- `ninja -C build check` boots the test ISO once in QEMU and runs all kernel (`ktest`), user
  (`utest`), and cycle-accurate microbenchmark (`tests/framework/bench.hpp`,
  `tests/{kernel,klib,user}/bench.cpp`) suites.
- `ninja -C build qemu_iommu` boots the test ISO behind Intel VT-d and AMD-Vi across `smp=1,2,4`.
- `ninja -C build qemu_stress` runs the multi-configuration QEMU test matrix.
- `cmake --build build --target docs` runs Doxygen over the code and these pages, with this one as
  the main page. The pages read just as well on their own, in any Markdown viewer.
