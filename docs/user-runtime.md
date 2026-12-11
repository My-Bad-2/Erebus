# User space

Userland is organized under `user/`:

| Directory             | Namespace    | What it is                                                                                                                                      |
|-----------------------|--------------|-------------------------------------------------------------------------------------------------------------------------------------------------|
| `user/libs/` (`sys/`) | `user::sys`  | thin `x86-64` system call wrappers returning `Result<T>`                                                                                        |
| `user/libs/` (`rt/`)  | `user::rt`   | runtime: `_start`, TLS, threads, heap, sync, `IoRing`, RPC, `tar`, ELF loader, `ProcessBuilder`, `StartupInfo`, registry, `pci`/`acpi`/`fb` clients |
| `user/root/`          | `user::root` | the root task (`user.elf`), running the service registry, fault monitor, and `initrd.tar` launcher                                              |
| `user/pci/`           | `user::pci`  | PCI/PCIe bus service (`pci.elf` packed into `initrd.tar`)                                                                                       |
| `user/acpi/`          | `user::acpi` | ACPI/uACPI service (`acpi.elf` packed into `initrd.tar`)                                                                                        |
| `user/fb/`            | `user::fb`   | Framebuffer console and surface compositor service (`fb.elf` packed into `initrd.tar`)                                                          |

A program defines `user::main() noexcept`. The runtime calls it once TLS and the initial thread's
IPC buffer are ready, and its return value becomes the exit status.

## System call wrappers

Every wrapper in `sys/` returns `sys::Result<T>`, an `std::expected` of the call's result or a
`sys::Error`. The error codes are the kernel's own, so a value in RAX means the same on both sides.

```cpp
const auto info = sys::mem::info();
if (!info) {
  sys::debug::print("mem_info failed: {}\n", sys::to_string(info.error()));
}
```

The types that cross into the kernel (`CapId`, `Message`, `IpcBuffer`, `BootInfo`, `ThreadStats`,
`MemoryInfo`, `FaultLabel`, error codes) are mirrored in `user/libs/include/sys/abi.hpp` and
`errors.hpp` rather than including kernel headers. `tests/kernel/core/user_abi.cpp` checks every
size, alignment, offset, and constant across both sides at compile time.

What each call does is in [syscalls.md](syscalls.md).

## How a program starts

The kernel starts a program's first thread at `_start` with a stack, an argument in RDI, and nothing
else: no thread-local storage, no IPC buffer, no constructors run. The runtime (`user/libs/src/rt/start.cpp`) fills that
in:

1. Thread-local storage: a copy of the program's TLS template, with the thread control block (`Tcb`)
   right after it, where FS points.
2. The thread's IPC buffer, which lives in that storage.
3. `.preinit_array` and `.init_array`, in order.
4. `user::main()`.

`rt::exit()` runs up to 64 registered `atexit()` handlers in reverse order (popping them under a
mutex so handlers registered during exit still run in LIFO order), then `.fini_array` in reverse,
then ends the process with `sys::proc::exit()`. Concurrent callers yield until the first exiting
thread finishes, while a recursive `exit()` from the same thread exits directly. `cxxabi.cpp`
provides thread-safe C++ static local guards (`__cxa_guard_acquire`/`release`/`abort`),
`__cxa_pure_virtual`, `__cxa_deleted_virtual`, `abort()`, `__assert_fail()`, and
`std::terminate()`.

### Thread-local storage layout

Static executables on x86-64 use the "variant II" layout:

```text
  base                                     tp = FS base
  | TLS template copy, zero-filled to the  | Tcb ...     |
  |  template's alignment                  |             |
```

`user/linker/linker.ld` merges `.tdata` into the read-only `:rodata :tls` load segment so the
master template is never modified in place, and exports `__tls_align` as an absolute symbol (`SHN_ABS`), loaded with
`mov $__tls_align`. Compiled code reads `%fs:0` (self-pointer at offset 0 of
`Tcb`) and accesses thread-local globals at fixed negative offsets below `tp`.

## Heap allocator

`rt::heap` (`rt/heap.hpp`, `user/libs/src/rt/heap.cpp`) provides `malloc`, `calloc`, `realloc`,
`aligned_alloc`, `free`, and global C++ `operator new`/`delete` (throwing forms call
`user::rt::abort()` on OOM under `-fno-exceptions`; `nothrow` overloads return null).

- **Slabs (`<= 1984` B, alignment `<= 128` B)**: 22 size classes (16 B to 1984 B) allocated from
  per-thread `PageHeader` slabs carved out of 2 MiB huge-page segments (`SegmentPool`, falling back
  to standalone 4 KiB VMAs when a 2 MiB mapping fails). Cross-thread frees go onto a lock-free
  MPSC `remote_free` list; exited threads hand remaining non-empty slabs to `g_abandoned` via
  `on_thread_exit()`, where other threads adopt them or `purge()` reclaims emptied pages.
- **Large / over-aligned allocations**: mapped directly with `sys::mem::allocate()` with a 64-byte
  `LargeHeader` placed immediately before the payload. Power-of-two mappings from 4 KiB to 64 KiB
  are cached across frees in `LargeCache` (4 entries per bucket). When alignment >= 128 places
  `LargeHeader` past offset 0 of the mapping, `alloc_large()` zeroes offset 0 so stale cached
  bytes cannot mimic `PAGE_MAGIC`; `find_page_header()` also validates slot class and offset.

## Synchronization

`rt::SpinLock`, `rt::Mutex`, `rt::LockGuard`, `rt::CondVar`, and `rt::Semaphore` (`rt/sync.hpp`,
`src/rt/sync.cpp`) handle user synchronization. `rt::SpinLock` and `rt::Mutex` use spinning for short
contention (`MAX_SPINS = 64`), and `Mutex` / `CondVar` park waiters on a lazy per-thread kernel
`Notification` stored in `tls::Tcb::park_bell` (falling back to `yield()` if allocation fails).
`rt::Semaphore` packs its 32-bit count and 32-bit waiter count into one 64-bit atomic word so
uncontended `try_acquire()`, `acquire()`, and `release()` stay lock-free, falling back to `Mutex`
and `CondVar` only when waiters are present.

## Threads

`sys::thread::spawn()` starts a bare thread with a stack and no TLS or IPC buffer. `rt::Thread`
allocates TLS and an IPC buffer in its trampoline (`user/libs/src/rt/thread.cpp`):

- `rt::Thread::spawn()` rejects null entries with `Error::InvalidArgument`.
- When the entry returns, the trampoline flushes thread-local slabs via `heap::on_thread_exit()`,
  clears the thread's IPC buffer (`set_buffer(nullptr)`) and `FS` base (`set_fs_base(nullptr)`),
  signals `done`, and exits via `sys::thread::exit()`.
- `join()` rejects self-join with `Error::DeadlockDetected`, waits on `done`, frees the TLS block
  and capabilities, and is called automatically in `~Thread()` if still joinable.

Threads started with `rt::Thread` must exit by returning from their entry so cleanup runs and
`done` is signaled.

## Shared-memory I/O rings

`rt::IoRingLayout`, `rt::IoRingClient`, and `rt::IoRingDriver` (`rt/io_ring.hpp`) wrap a pair of
lock-free cache-line-padded SPSC queues (`SharedSpscQueue`, power-of-two capacity >= 2) mapped from
a `SharedVmObject` with `driver_doorbell` and `client_doorbell` notifications:

- Producer and consumer keep private shadow `m_local_tail` / `m_local_head` counters and validate
  the peer's atomic index against `Capacity` before indexing `slots`, returning
  `Error::InvalidState` if a peer corrupts shared indices.
- `next_request()`/`next_response()` arm `needs_wakeup` with a full fence (`seq_cst`) before
  re-checking the ring to close missed-wakeup races; `arm_wakeup()`/`disarm_wakeup()` expose the
  same protocol for callers multiplexing on a bound notification.

## RPC and service registry

`user::rt::rpc` (`rt/rpc.hpp`) wraps register + overflow IPC framing and capability transfer:

- `Payload` structs (trivially copyable, standard layout, <= 504 bytes) serialize across inline
  registers (`words[0..5]`) and `IpcBuffer::overflow_words`.
- `Reader` (`Request` alias) validates `word(i)` against `word_count()` (returning 0 past the end)
  and bounds `cap_count()` by both `MsgTag::extra_caps()` and `received_cap_count` (the kernel fast
  path leaves `received_cap_count` stale on register-only receives). `release_caps()` deletes unused
  received capabilities to prevent CSpace leaks.
- `call_bytes()`, `call()`, `call_raw()`, and `call_void()` map server error statuses and `KernelError`
  tags (never returning `Error::Success` as an error); `Reply` stages overflow data and capabilities
  right before `reply_recv()`/`reply()`. `Server::run()` runs the `reply_recv()` event loop, uses
  an atomic `m_running` flag for cross-thread `stop()`, and preserves any configured `fault_endpoint`
  while binding/unbinding its optional notification.

`user::rt::registry` (`rt/registry.hpp`) provides `publish()`, `lookup()`, `wait_for()`, and
`unpublish()` against `StartupInfo::registry_cap()` (`Op::Register`, `Lookup`, `WaitLookup`,
`Unregister`, 31-char service names).

## Boot info, TAR, ELF64 loader, `StartupInfo`, and root task

### `BootInfo` and `StartupInfo`

The root task receives a read-only `sys::BootInfo` v5 page in RDI, validated by `rt::boot_info()`.
Besides hardware capabilities (`iommu`, `irq_control`, `device_memory`, `io_port`) and
`pci_config()`, v5 includes `initrd` (a read-only `SharedVmObject` capability), `initrd_size`,
`rsdp_phys` (the physical address of the ACPI RSDP), and `framebuffer` (`BootInfo::Framebuffer`,
carrying a `WriteCombining` `MmioRegion` capability, geometry, pixel masks, EDID dimensions, and
rotation).

Child services launched by `rt::ProcessBuilder` receive a read-only `rt::StartupInfo` page
(`STRTINFO` v3, validated by `rt::startup_info()` in `rt/startup.hpp`, which also runs
`rt::validate_framebuffer()` on any framebuffer descriptor) containing:

- `registry_cap()`: minted endpoint to `ServiceRegistry` (`ClientCall | Grant` by default).
- `caps()` / `find_cap()` / `find_cap_entry()` / `has_cap()`: table of `NamedCap` descriptors
  granted into the child's CSpace.
- `pci_configs()`: slice of `BootInfo::PciConfig` windows granted to hardware drivers.
- `rsdp_phys`: physical ACPI RSDP address (non-zero only for the ACPI service).
- `framebuffer`: `BootInfo::Framebuffer` granted via `ProcessBuilder::with_framebuffer()` (for the
  framebuffer service).

### `rt::tar`, `rt::elf`, and `rt::ProcessBuilder`

- **`rt::tar`** (`rt/tar.hpp`): zero-copy POSIX ustar / GNU tar parser (`for_each()`,
  `find_entry()`, `find()`). Validates checksums, `"ustar\0"`/`"ustar "` headers, aligned bounds,
  and rejects truncated trailing blocks; `Entry::is_safe_path()` rejects empty names, absolute
  paths, and `..` traversal components.
- **`rt::elf`** (`rt/elf.hpp`, `src/rt/elf.cpp`): static `ET_EXEC` x86-64 ELF loader (`load_into()`,
  `spawn()`). Performs two-pass validation before mapping into the target process: checks lower-half
  user bounds `[4096, 0x800000000000)`, rejects `PF_W | PF_X`, verifies `p_align` congruency,
  rejects overlapping `PT_LOAD` ranges, and requires `e_entry` to fall within an executable
  `PT_LOAD` segment, unmapping partial segments on error.
- **`rt::ProcessBuilder`** (`rt/process_builder.hpp`, `src/rt/process_builder.cpp`): builds a child
  process from an ELF image, configures fault/registry endpoints, optional `rsdp_phys`
  (`with_rsdp()`), optional framebuffer (`with_framebuffer()`), and named/PCI capabilities
  (checking for duplicate cap names and overflowing bounds), maps its `StartupInfo` page, and starts
  its initial thread.

### Root task architecture

When built without `EREBUS_USER_TESTS`, `user/root/` splits supervisor setup, service policy, and
process lifecycle across focused modules (`root_objects` library linked into `user` and `user_test`):

- `root::ServiceRegistry` (`include/registry.hpp`, `src/registry.cpp`): stores registered entries
  and deferred `WaitLookup` waiters in intrusive `ulib::AvlTree` trees keyed by service name (and
  monotonic sequence for FIFO wakeups). Serves `Register`, `Lookup`, `WaitLookup` (blocking callers
  via `save_reply()` until registration), `Unregister` (enforcing exact owner-badge matching), and
  `UnregisterOwner` (unbadged supervisor only). Enforces `MAX_ENTRIES = 256` and
  `MAX_WAITERS = 256`, validates NUL termination of wire names, allocates nodes before consuming
  reply caps, and replies with `InvalidState` to remaining waiters on destruction.
- `root::run_fault_monitor` (`include/fault_monitor.hpp`, `src/fault_monitor.cpp`): logs child
  `FaultLabel` messages (`PageFault`, `UserException`, `CapFault`) and returns `Error::PageFault`
  so faulting children terminate cleanly.
- `root::Supervisors` (`include/supervisors.hpp`, `src/supervisors.cpp`): owns `registry_ep`,
  `fault_ep`, `ServiceRegistry`, and both supervisor threads, revoking and closing endpoints before
  joining threads on teardown or partial startup failure.
- `root::ServiceContext` & `configure_child_caps()` (`include/service_policy.hpp`,
  `src/service_policy.cpp`): pre-creates endpoints (`pci`, `fb` when a framebuffer is present,
  `pci_raw_ep`, `acpi_ep`) and grants per-service capabilities plus badged client handles for
  owner-tracked services (`pci`, `fb`) so `ReleaseOwner` revokes claims when a client exits:
  - `"pci"` receives `iommu`, `irq_control`, `device_memory`, `pci_configs`, `service_ep`, and
    `raw_ep` (`ServerEndpoint`).
  - `"acpi"` receives `rsdp_phys`, `device_memory`, `io_port`, `irq_control`, `service_ep`
    (`ServerEndpoint`), and `pci_raw` (`ClientCall` to `pci_raw_ep`).
  - `"fb"` receives `framebuffer` (`ReadWrite`) and `service_ep` (`ServerEndpoint`).
  - Other children receive badged `"pci"` and `"fb"` discovery handles (`ClientCall | Grant`, badge
    equal to the child's badge).
- `root::ProcessManager` (`include/launcher.hpp`, `src/launcher.cpp`): maps `bi.initrd`, launches
  safe `.elf` entries via `rt::tar::for_each` and `ProcessBuilder` with unique badges (`>= 2`),
  tracks live children in an intrusive `ulib::AvlTree` keyed by `ProcessId`, drops ephemeral and
  unlaunched endpoints after the scan, and reaps `ANY_CHILD` until empty. On child exit,
  `cleanup_pid()` runs an iterative worklist that probes tracked services (`pci`, `fb`) for liveness
  before calling `ReleaseOwner`, unpublishes the child's registry entries, and releases its thread
  and process capabilities.
- `cap_util.hpp`: `close_cap()` and `revoke_and_close()` capability cleanup helpers.

## Core user-space services

### PCI service (`user/pci/`, `rt/pci.hpp`)

`pci.elf` maps delegated ECAM windows (`EcamSpace`), enumerates buses, bridges, BARs, and extended
capabilities (`Topology`), and tunes common `MaxPayloadSize` and Relaxed Ordering across the PCIe
tree (`tune_pcie_tree()`). Clients talk to it via `rt::pci::Client`:

- **Discovery and claiming**: `Count`, `GetByIndex`, `Find`, `Claim` (returns a badged device
  endpoint), `Release`, and supervisor-only (`badge == 0`) `ReleaseOwner`.
- **Device control (badged device handle)**: `GetBar`, `SetupDma` (second/first-stage domains,
  PASID, ATS, nested translation), `EnableBusMaster`, `AllocMsix` / `AllocMsi` / `AllocGsi` /
  `EnableIntx` / `MoveIrq` / `MaskIrq` / `ReleaseIrqs`, `ReadConfig` / `WriteConfig` / `FindCap` /
  `GetVendorCap`, `ResetFlr`, `SetPower`, `SetMrrs`, `SwizzleIntx`, and `EnableSriov`.

It publishes `"pci"` in `ServiceRegistry` with a non-zero public badge (`1`) so registry clients
cannot invoke `ReleaseOwner`, protects active boot display controllers (`class == 0x03` with
`Command.MemorySpace` enabled) from unprivileged claims, runs two worker threads on `service_ep` to
avoid head-of-line blocking, and serves `RawConfigRead` / `RawConfigWrite` for ACPI on a separate
`raw_ep` worker so `pci -> acpi` (`_PRT` routing) cannot deadlock against `acpi -> pci` config-space
callbacks.

### ACPI service (`user/acpi/`, `rt/acpi.hpp`)

`acpi.elf` links full `uacpi::user` (`third_party/uacpi-wrapper/CMakeLists.txt`: AML interpreter,
namespace, GPEs, and fixed events) over a user-space OSAL (`kernel_api.cpp`) built on
`DeviceMemory`, `IoPort`, `IrqControl`, `StartupInfo::rsdp_phys`, and the `pci_raw` endpoint
(`pci_bridge.cpp`).

It publishes `"acpi"` in `ServiceRegistry` with a non-zero public badge (`1`) and serves
`rt::acpi::Client`: `GetInfo`, `RoutePciIrq` (`_PRT`), `ListDevices`, `FindDeviceByHid`,
`GetDeviceResources`, `GetTable`, and `SubscribeEvents` / `UnsubscribeEvents` (delivering power and
sleep button events to a subscriber `Notification`). `EvalInteger` and `SetPowerState` (`Shutdown`
S5 and `Reboot`; `SleepS3` currently returns `NotImplemented`) are restricted to unbadged
(`badge == 0`) callers.

### Framebuffer service (`user/fb/`, `rt/fb.hpp`)

`fb.elf` maps `StartupInfo::framebuffer` Write-Combining via `LimineFbBackend`, publishes `"fb"` in
`ServiceRegistry` with public badge `1` (`ClientCall | Grant`), and runs two RPC workers alongside a
60 Hz VT100/ANSI console thread (`Console`, `VtParser`, `TextGrid` with 512-line scrollback,
`ConsoleRenderer`, and PSF2 `BitmapFont` / `FontRenderer`):

- **Blitting and SIMD** (`blitter.hpp`, `dirty.hpp`): `DirtyRegion<16>` coalesces dirty rectangles;
  `stream_copy()` and `stream_swap_rb()` stream Write-Back surfaces to Write-Combining VRAM using
  `ulib::simd::NativeSimd` non-temporal stores followed by `sfence()`, with scalar conversion staging
  for 24-bpp and custom-mask formats.
- **Client surfaces and console** (`rt::fb::Client`, `rt::fb::Surface`, `FbService`): clients attach
  read-only `SharedVmObject` BGRX8888 surfaces (`AttachSurface`, `DetachSurface`, `Present`), write
  to or clear the console (`ConsoleWrite`, `ConsoleClear`), and query panel geometry (`GetInfo`).
  Active client presents suppress console flushing until all surfaces detach or `ReleaseOwner`
  (supervisor badge `0` only) reclaims an exited owner's surfaces.

## Printing

`sys::debug::print()` formats with `ulib` (`kformat`) and writes to the kernel log, truncating
lines at `MAX_LOG_BYTES` (512 bytes).

## Tests

The user test image is built from `user_objects` + `user/root/src/main.cpp` + `tests/user/` +
`tests/klib/`, with `EREBUS_USER_TESTS` defined. `tests/user/` covers syscalls, runtime, capabilities,
IPC rings, `acpi_service.cpp`, `pci_service.cpp`, `fb_blitter.cpp`, `fb_service.cpp`, and
cycle-accurate microbenchmarks (`bench.cpp`, `fb_bench.cpp` using `tests/framework/bench.hpp`). `ninja -C build check` (and `qemu_iommu` behind Intel VT-d /
AMD-Vi) boots `kernel_test` with `user_test` as its root task and expects exit status 0.
`KTEST_ALL_CPUS` runs on one `rt::Thread` per online CPU (`sys::thread::cpu_count()`, up to 64);
`KTEST_LAST` and `KTEST_DESTRUCTIVE` run single-CPU cleanup and teardown tests after `Normal` tests.

## Things that bite

- Never call `sys::thread::exit()` from an `rt::Thread`. Return from the entry so heap abandonment,
  IPC buffer teardown, and `done` signaling run.
- `sys::thread::spawn()` threads cannot use `tls::`, `rt::heap`, blocking `rt::Mutex`, or
  overflow/cap IPC until they install TLS and an IPC buffer.
- Change an ABI type in both `kernel/include/core/syscall/abi.hpp` and `user/libs/include/sys/abi.hpp`,
  or `tests/kernel/core/user_abi.cpp` fails the build.
- Quota numbers drift briefly across syscalls because destroyed objects are finalized asynchronously
  by kernel threads.

## Where to find it

| File                                                                            | What's in it                                                                                                 |
|---------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------------|
| `user/CMakeLists.txt`                                                           | `add_initrd_elf()` macro and `initrd.tar` packing                                                            |
| `user/libs/include/sys/syscalls.hpp`                                            | system call wrappers (`user::sys`)                                                                           |
| `user/libs/include/sys/abi.hpp`, `errors.hpp`, `invoker.hpp`                    | shared ABI structs, error codes, `SyscallInvoker`                                                            |
| `user/libs/include/rt/runtime.hpp`, `thread.hpp`, `sync.hpp`                    | `_start`/`exit`, `rt::Thread`, blocking sync                                                                 |
| `user/libs/include/rt/heap.hpp`, `user/libs/src/rt/heap.cpp`                    | per-thread slab and large/aligned allocator                                                                  |
| `user/libs/include/rt/io_ring.hpp`                                              | shared-memory `IoRingClient` / `IoRingDriver`                                                                |
| `user/libs/include/rt/rpc.hpp`, `registry.hpp`, `pci.hpp`, `acpi.hpp`, `fb.hpp`     | RPC framing/server loop, registry, PCI, ACPI, and framebuffer clients                                        |
| `user/libs/include/rt/tar.hpp`, `elf.hpp`, `startup.hpp`, `process_builder.hpp` | `tar`, W^X ELF loader, child `StartupInfo`, `ProcessBuilder`                                                 |
| `user/libs/src/rt/`                                                             | `start.cpp`, `tls.cpp`, `thread.cpp`, `sync.cpp`, `heap.cpp`, `elf.cpp`, `process_builder.cpp`, `cxxabi.cpp` |
| `user/root/include/`, `user/root/src/`                                          | `root_objects`: `registry`, `fault_monitor`, `supervisors`, `service_policy`, `launcher`, `cap_util`, `main` |
| `user/pci/`                                                                     | PCI/PCIe bus service (`ecam`, `topology`, `bar`, `caps`, `irq`, `acpi_irq`, `iommu`, `power`, `sriov`)       |
| `user/acpi/`                                                                    | ACPI/uACPI service (`osal`, `kernel_api`, `pci_bridge`, `service`)                                           |
| `user/fb/`                                                                      | Framebuffer service (`limine_backend`, `blitter`, `dirty`, `service`, `console/`, `font/`)                   |
| `user/linker/linker.ld`                                                         | ELF segment layout and `__tls_align` export                                                                  |
