# Erebus

<div align="center">
<picture><source media="(prefers-color-scheme: dark)" srcset="https://www.shieldcn.dev/github/ci/My-Bad-2/Erebus.svg?variant=secondary&amp;mode=dark&amp;font=space-grotesk"><img alt="CI" src="https://www.shieldcn.dev/github/ci/My-Bad-2/Erebus.svg?variant=secondary&amp;mode=light&amp;font=space-grotesk"></picture>
<picture><source media="(prefers-color-scheme: dark)" srcset="https://www.shieldcn.dev/github/release/My-Bad-2/Erebus.svg?variant=ghost&amp;mode=dark&amp;font=space-grotesk"><img alt="Release" src="https://www.shieldcn.dev/github/release/My-Bad-2/Erebus.svg?variant=ghost&amp;mode=light&amp;font=space-grotesk"></picture>
<picture><source media="(prefers-color-scheme: dark)" srcset="https://www.shieldcn.dev/github/license/My-Bad-2/Erebus.svg?variant=ghost&amp;mode=dark&amp;font=space-grotesk"><img alt="License" src="https://www.shieldcn.dev/github/license/My-Bad-2/Erebus.svg?variant=ghost&amp;mode=light&amp;font=space-grotesk"></picture>
<picture><source media="(prefers-color-scheme: dark)" srcset="https://www.shieldcn.dev/github/last-commit/My-Bad-2/Erebus.svg?variant=secondary&amp;mode=dark&amp;font=space-grotesk"><img alt="Last commit" src="https://www.shieldcn.dev/github/last-commit/My-Bad-2/Erebus.svg?variant=secondary&amp;mode=light&amp;font=space-grotesk"></picture>
<br />
<picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/C%2B%2B.svg?variant=ghost&amp;brand=cplusplus&amp;size=default&amp;mode=dark&amp;font=space-grotesk"><img alt="C++" src="https://shieldcn.dev/badge/C%2B%2B.svg?variant=ghost&amp;brand=cplusplus&amp;size=default&amp;mode=light&amp;font=space-grotesk"></picture>
<picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Compiled%20using-CMake-064F8C.svg?logo=cmake&amp;logoColor=fff&amp;variant=ghost&amp;size=default&amp;mode=dark&amp;font=space-grotesk"><img alt="Compiled using CMake" src="https://shieldcn.dev/badge/Compiled%20using-CMake-064F8C.svg?logo=cmake&amp;logoColor=fff&amp;variant=ghost&amp;size=default&amp;mode=light&amp;font=space-grotesk"></picture>
<br />
<picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Runs%20on-hopes%20%26%20dreams-FF69B4.svg?variant=ghost&amp;size=default&amp;mode=dark&amp;font=space-grotesk"><img alt="Hopes &amp; Dreams" src="https://shieldcn.dev/badge/Runs%20on-hopes%20%26%20dreams-FF69B4.svg?variant=ghost&amp;size=default&amp;mode=light&amp;font=space-grotesk"></picture>
</div>

Erebus is a hobby kernel for x86-64 PCs, written in C++.

What it has so far:

- A buddy allocator for physical memory, split per NUMA node and per mobility class, with
  per-CPU page caches in front of it. Blocks go from 4 KiB all the way up to 1 GiB.
- SLUB-style slab caches and a kernel heap on top of that.
- Address spaces built on VMAs: 4- or 5-level paging, PCID, memory filled in on the first
  fault, stacks that grow by themselves, and copy-on-write (🐄).
- Every CPU brought up, on x2APIC or xAPIC, with an I/O APIC for device interrupts and cross-CPU calls (IPIs).
- A preemptive tickless scheduler: EEVDF for ordinary threads, FIFO for real-time ones, one run queue per CPU, and work
  stealing.
- Blocking primitives: mutexes, semaphores, condition variables, completions and sleeps.
- Per-CPU timers with nanosecond deadlines, on the TSC-deadline timer or the APIC countdown,
  whichever the CPU has.
- Deferred calls for the slow half of an interrupt handler (they can't fail or overflow), and work queues for work that
  needs to sleep, with a pool of kernel threads on every NUMA node.
- Kernel daemons: a thread reaper that keeps stacks around for reuse, and per-node reclaim and compaction threads that
  empty slab caches and per-CPU page caches when a node runs low.
- Processes with their own address spaces, user threads, and fork() with copy-on-write. Kernel threads borrow whatever
  page tables were loaded last instead of switching.
- A monotonic clock on the invariant TSC, calibrated against the HPET, or the ACPI PM timer as a fallback.
- IOMMU (Both Intel-VTD and AMD-Vi).
- A ring-3 userspace stack: root task with dynamic service registry, PCI/ACPI/framebuffer+VT console services, and a block stack (`blk_mgr`, `ramdisk`, `ahci`, `nvme`).

How each part works, and why it's built that way, is explained in [docs/](docs/README.md).

## Building

Prerequisites:

- Clang and LLD (CI uses LLVM 23).
- CMake 3.28 or newer.
- xorriso.
- QEMU (`qemu-system-x86_64`) and Python 3.
- Doxygen and Graphviz (Optional).

```sh
git clone --recursive https://github.com/My-Bad-2/Erebus.git
cd Erebus
cmake --preset debug
cmake --build --preset debug
```

That leaves you with `build-debug/erebus.iso`, the kernel, and `build-debug/erebus-test.iso`,
the same kernel with its tests built in. The `release` preset does the same thing in `build/`,
with -O3 and ThinLTO. If you only want the kernel, `release-no-tests` builds the same Release
`erebus.iso` in `build-release-no-tests/` and skips the test images, along with the targets that
boot them (`check`, `qemu_stress`, `qemu_iommu`). Any build can do that with
`-DEREBUS_BUILD_TESTS=OFF`.

`erebus.iso` also carries this README, `LICENSE.md`, and the licenses of the third-party code in
it under `license/` (Limine, uACPI, Zydis and Zycore, freestanding-lgrt, and GCC's freestanding
C++ headers).

If the LLVM you want isn't the one on your `PATH`:

```sh
cmake --preset debug -DLLVM_PREFIX=/usr/lib/llvm-23
```

## Running

```sh
cmake --build --preset debug --target qemu_run        # a QEMU window + terminal as serial console
cmake --build --preset debug --target qemu_headless   # no window.
cmake --build --preset debug --target qemu_nvme       # boot with an attached NVMe disk image
cmake --build --preset debug --target qemu_sata       # boot with an attached SATA (AHCI) disk image
cmake --build --preset debug --target qemu_debug      # For debugging (duh!)
```

For `qemu_debug`, attach with `gdb build-debug/kernel/kernel -ex 'target remote :1234'`. KASLR is on, by default, in
`misc/limine.conf`.

The guest gets 2 GiB of memory, 4 CPUs, `-cpu max`, and KVM when the host has it. To change that:

```sh
cmake --preset debug -DEREBUS_QEMU_SMP=16 -DEREBUS_QEMU_MEMORY=8G
```

Other parameters are `EREBUS_QEMU_CPU`, `EREBUS_QEMU_ACCEL` (`auto`, `kvm`, `hvf`, `whpx`, `tcg`),
`EREBUS_QEMU_DISK_SIZE` (default `1M`, for `qemu_nvme`/`qemu_sata`), and `EREBUS_QEMU_EXTRA_ARGS`.

<p align="center">
  <img src="misc/assets/screenshot.png" alt="Demo Screenshot">
</p>

## Testing

The tests run inside the kernel. A second image, `kernel_test`, is linked from the same objects as the real kernel plus
everything under `tests/`. It boots in QEMU, runs every test, reports on the serial console, and exits QEMU with status 1
if everything passed or 3 if something failed.

```sh
cmake --build --preset debug --target check    # one boot, console on screen
ctest --preset kernel                          # the same boot through CTest, after a build
cmake --workflow --preset check                # configure, build and test in one go
```

A run should look like this:

```text
ktest: running 706 tests on 4 CPUs
ktest: pass CSpace.a_capability_is_found_until_it_is_removed_and_never_again (2 ms)
...
ktest: 688 passed, 0 failed, 18 skipped
ktest: ALL PASSED
```

The stress test boots the test kernel on a whole matrix of machines: 1, 2, 4 and 8 CPUs, plus 8 CPUs laid out as two
sockets of two hyperthreaded cores, so the load balancer has more than one cache to think about; 512 MiB and 2 GiB;
one NUMA node or two; and CPU models with x2APIC, the TSC-deadline timer, PCID/INVPCID/FSGSBASE, the hardware RNG,
compacted XSAVE, or XSAVE itself taken away.

```sh
cmake --preset release
cmake --build --preset release --target qemu_stress
```

`cmake --workflow --preset stress` does both. The matrix lives in the `EREBUS_QEMU_STRESS_*`
cache variables (`-DEREBUS_QEMU_STRESS_JOBS=4` boots four at a time, if you have the cores),
and every boot leaves its serial log in `build/qemu_stress/`.

### Writing a test

Put a `.cpp` file anywhere under `tests/`:

```cpp
#include "utils/maths.hpp"

#include "ktest.hpp"

namespace maths = kernel::utils::maths;

KTEST(Maths, alignment) {
  KEXPECT_EQ(maths::align_up(0x1234, 0x1000), 0x2000);
  KEXPECT(maths::is_aligned(0x3000, 0x1000));
}
```

`KEXPECT_*` reports a failure and carries on, and `KREQUIRE_*` reports it and leaves the test. `KTEST_ALL_CPUS` runs the
body on every CPU at the same time, and `KTEST_SKIP` gives up politely when the machine can't run the test. The whole
framework is described in [tests/framework/ktest.hpp](tests/framework/ktest.hpp).

## Arch levels

By default, the kernel is built for `x86-64-v2`, which any x86-64 CPU since Intel Nehalem or AMD
Bulldozer should be able to run. If you know your target CPU, you can be pickier:

```sh
cmake --preset release -DEREBUS_ARCH_LEVEL=x86-64-v3   # or x86-64-v4, znver4, znver5
```

## Miscellaneous

Each of these wants its configure preset run once first: `cmake --preset release` before the
docs, `cmake --preset lint` before the lint build.

| Command                                              | What you get                                                                           |
|------------------------------------------------------|----------------------------------------------------------------------------------------|
| `cmake --build --preset docs`                        | The `docs/` pages and the API as HTML in `build/docs/html/`, and the API as JSON in `build/docs/api.json` |
| `cmake --build --preset lint`                        | A Debug build in `build-lint/`, with clang-tidy going over the code                    |
| `cmake --build --preset debug --target format`       | Everything run through clang-format                                                    |
| `cmake --build --preset debug --target format_check` | The same check, without touching any file                                              |

Two more options: `-DEREBUS_UBSAN=ON` makes undefined behaviour trap, and `-DEREBUS_WERROR=ON` turns every warning
into an error. By default only the warnings that are almost always bugs stop the build.

## Project structure

```text
kernel/        the kernel: boot, hal, memory, sched, proc, drivers, crypto, patch, utils
common/        shared subprojects: api/, base/, simd/, libc/, containers/, crypto/, format/
user/          the ring-3 root task, userspace libraries, services, and drivers
docs/          how each part works and why, and the system call reference
tests/         the in-kernel test framework, and the tests
cmake/         build modules, the QEMU test runner, Doxygen templates
third_party/   submodules, and the recipes for the Limine and OVMF downloads
misc/          limine.conf
```

## License

Erebus is released under the BSD 3-Clause License; see [LICENSE.md](LICENSE.md).
Copyright 2026 Yash Verma.

## Third-party code

None of this would be possible without other people's work. Thank you, all of you.

| Project                                                                                         | Contributors                                                                                                |
|-------------------------------------------------------------------------------------------------|-------------------------------------------------------------------------------------------------------------|
| [Limine](https://github.com/Limine-Bootloader/Limine)                                           | by Mintsuki and contributors                                                                                |
| [uACPI](https://github.com/uACPI/uACPI)                                                         | by Daniil Tatianin, and Contributors                                                                        |
| [Zydis](https://github.com/zyantific/zydis) and [Zycore](https://github.com/zyantific/zycore-c) | by Florian Bernd, Joel Höner, and contributors                                                              |
| [freestanding-cxx-hdrs-gnu](https://github.com/osdev0/freestanding-cxx-hdrs-gnu)                | by The GNU Compiler Collection (GCC) project team                                                           |
| [freestanding-lgrt](https://github.com/osdev0/freestanding-lgrt)                                | by The LLVM Project developer community (thanks to Mintsuki for separating out the freestanding components) |
| [edk2-ovmf](https://github.com/osdev0/edk2-ovmf-stable-bins)                                    | by the TianoCore community                                                                                  |

Each submodule carries its own license file under `third_party/`, and Limine's comes with the
download.
