# User space

Everything under `user/` is what a user program is built with. It has two layers:

| Layer | Namespace | What it is |
|---|---|---|
| `sys/` | `user::sys` | one thin wrapper per system call, returning `Result<T>` |
| `rt/` | `user::rt` | the runtime: start-up, exit, thread-local storage, threads |

A program defines `user::main()`. The runtime calls it once everything is set up, and its return
value becomes the exit status. `user/src/main.cpp` is the root task that boots with the kernel. For
now it prints a greeting and the memory figures, and ends.

## System call wrappers

Every wrapper in `sys/` returns `sys::Result<T>`, an `std::expected` of the call's result or a
`sys::Error`. The error codes are the kernel's own, so a value in RAX means the same on both sides.

```cpp
const auto info = sys::mem::info();
if (!info) {
  sys::debug::print("mem_info failed: {}\n", sys::to_string(info.error()));
}
```

The types that cross into the kernel (`CapId`, `Message`, `IpcBuffer`, `BootInfo`, the error codes)
are declared again in `sys/abi.hpp` and `sys/errors.hpp` instead of being shared with the kernel's
headers, so user code doesn't pull in kernel headers. `tests/kernel/core/user_abi.cpp` compares
every value and offset on both sides at compile time, so a change to one side alone fails the build.

What each call does is in [syscalls.md](syscalls.md).

## How a program starts

The kernel starts a program's first thread at `_start` with a stack, an argument in RDI, and nothing
else: no thread-local storage, no IPC buffer, no constructors run. The runtime (`src/rt/start.cpp`)
fills that in:

1. Thread-local storage: a copy of the program's TLS template, with the thread control block right
   after it, where FS points.
2. The thread's IPC buffer, which lives in that storage.
3. `.preinit_array` and `.init_array`, in order.
4. `user::main()`.

`rt::exit()` runs up to 64 registered `atexit()` handlers in reverse order (popping them under a
lock so handlers registered during exit still run in LIFO order), then `.fini_array` in reverse,
then ends the process with `sys::proc::exit()`. Concurrent callers wait for the first exiting
thread, while a recursive `exit()` from the same thread skips the remaining handlers and exits
directly. `user/src/rt/cxxabi.cpp` also provides thread-safe C++ static local guards
(`__cxa_guard_acquire`/`release`/`abort`), `__cxa_pure_virtual`, `__cxa_deleted_virtual`,
`abort()`, `__assert_fail()`, and `std::terminate()`.

### Why thread-local storage

The kernel keeps one IPC buffer per thread, so the user side's pointer to it has to be per thread
too. A process-wide global would make a second thread share the first thread's buffer, or never
register one. Thread-local storage is the natural place for it.

Static executables on x86-64 use the "variant II" layout:

```text
  base                                     tp = FS base
  | TLS template copy, zero-filled to the  | Tcb ...     |
  |  template's alignment                  |             |
```

The linker script (`user/linker/linker.ld`) merges `.tdata` into the read-only `:rodata :tls` load
segment so the master template is never modified in place, and exports `__tls_align` as an
absolute symbol (`SHN_ABS`), which `tls.cpp` loads as an immediate (`mov $__tls_align`). The linker
turns a thread-local variable into a fixed negative offset from `tp`: minus the template's size
rounded up to its alignment, plus the variable's place in it. So the copy has to end exactly at
`tp`. The first word of the control block points at itself, because compiled code reads `%fs:0` to
find thread-local variables.

## The root task's boot information

The root task is the only program the kernel hands anything to directly. Its start argument is the
address of a read-only `BootInfo` page, which `rt::boot_info()` checks (magic, version, size) and
returns. It holds the capabilities for driving hardware (`IrqControl`, `DeviceMemory`, the IOMMU) and
the PCI configuration space as a list of pieces (`pci_config()`). For any other process,
`rt::boot_info()` returns null, and `rt::start_argument()` is whatever its parent chose.

See [devices.md](devices.md) for what those capabilities do.

## Threads

`sys::thread::spawn()` starts a thread with a stack and nothing else, so it can't use thread-local
storage or IPC. `rt::Thread` is the way to start one that can:

```cpp
auto thread = rt::Thread::spawn("worker", &work, &state);
...
thread->join();
```

`rt::Thread::spawn()` rejects a null entry with `Error::InvalidArgument`. Before the entry runs, the
runtime gives the thread its own TLS block and IPC buffer. When the entry returns, the trampoline
clears its IPC buffer and `FS` base before signaling its `done` notification so `join()` can
safely tear down the TLS block right after `wait()` returns. `join()` rejects self-join with
`Error::DeadlockDetected`, waits on `done`, and then frees the storage and both capabilities. Like
`std::jthread`, a `Thread` destroyed while still joinable joins first.

A thread started this way has to end by returning from its entry. One that calls
`sys::thread::exit()` itself never signals, and joining it waits forever.

Threads started with the raw `spawn()`, and the child of `proc_fork`, have no TLS and no IPC buffer.
The child of `proc_fork_here` inherits both from the thread that forked.

## Printing

`sys::debug::print()` formats with klib (see [klib.md](klib.md)) and sends the line to the kernel log.
Anything past `MAX_LOG_BYTES` is cut off.

## Tests

The user test image is built from the same runtime plus `tests/user/` and the klib tests, with
`EREBUS_USER_TESTS` defined. The test kernel boots it as the root task (`ninja -C build check`, and
behind Intel VT-d / AMD-Vi with `ninja -C build qemu_iommu`) and waits for its exit status: 0 means
every user test passed. A `KTEST_ALL_CPUS` test runs on one `rt::Thread` per online CPU
(`sys::thread::cpu_count()`), up to 64; `KTEST_LAST` and `KTEST_DESTRUCTIVE` run single-CPU cleanup
and teardown tests after `Normal` tests finish.

## Things that bite

- Never call `sys::thread::exit()` from an `rt::Thread`. Return from the entry instead.
- A thread from raw `sys::thread::spawn()` can't use IPC beyond what fits in registers.
- Change an ABI type on both sides, or `user_abi.cpp` fails the build.
- Quota numbers drift between calls: objects from earlier work are destroyed later, on a kernel
  thread. Compare them with a margin.

## Where to find it

| File | What's in it |
|---|---|
| `user/include/sys/syscalls.hpp` | the wrappers, grouped by family |
| `user/include/sys/abi.hpp` | numbers and types shared with the kernel |
| `user/include/sys/errors.hpp` | error codes and `Result<T>` |
| `user/include/rt/runtime.hpp` | start-up, exit, `boot_info()` |
| `user/include/rt/thread.hpp` | `rt::Thread` |
| `user/src/rt/` | `_start`, TLS, thread trampoline, C++ runtime hooks |
| `user/linker/linker.ld` | the program's memory layout |
