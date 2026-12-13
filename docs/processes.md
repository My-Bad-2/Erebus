# Processes

A process is a running program: an address space, the user threads that run in it, and a place in
a family tree of processes. The kernel keeps processes simple. It starts them, gives them memory,
ends them, and lets a parent collect a child's exit status. Everything else a program might
expect from an operating system comes from servers in user space.

## The tree

Process 0 is the kernel itself. It has no address space and no threads of its own, but it's the
parent of every process the kernel starts, and it adopts every process whose parent went away
first.

```text
  process 0 (kernel)
    |-- root task          started from the boot module, gets the boot information
    |     |-- child
    |     +-- child
    +-- orphans            adopted when their parent ended first
```

A process created by a user process shares its parent's memory quota. Starting more processes is
no way to get more memory. Only a child of process 0 starts a new tree with a quota of its own (see
[memory.md](memory.md)).

## A process's life

```text
  Running --exit()--> Exiting --last thread destroyed--> Zombie --wait_child()--> Dead
```

| State | Meaning |
|---|---|
| `Running` | its threads run, or it has none yet |
| `Exiting` | `exit()` was called; threads are on their way out, and no new ones start |
| `Zombie` | every thread and the address space are gone; only the status is left for the parent |
| `Dead` | collected, and about to be freed |

`exit()` can come from anywhere (except an NMI) and only the first call counts. It asks every
thread to stop. A thread stops on its next way back to ring 3, which comes soon: a thread running
in ring 3 on another CPU gets an IPI to bring it into the kernel.

When the last thread is destroyed (by `kreaperd`, see [scheduler.md](scheduler.md)), the process
lets go of its address space, hands its children to process 0, wakes any waiter on
`m_child_exit_wq` while holding the tree lock just before storing `Zombie` (so a woken parent on
another CPU can't reap and free the `Process` while `finish()` is still running), and becomes a
zombie. This happens at the last thread's destruction, not at `exit()`, because only then can no
thread still be on its way through the address space.

A process nobody will wait for (one that lost its parent) is freed right away, instead of
becoming a zombie that nobody collects.

### Faults

Page faults the address space can resolve, like demand paging or a stack that needs to grow, never
get this far. A fault nothing in the kernel resolves goes to the thread's fault endpoint first, if
it has one (see [capabilities-and-ipc.md](capabilities-and-ipc.md)). The thread waits there like a
caller, and when the handler answers, the thread goes back and tries the instruction again. That's
how a pager or a debugger in user space works: it maps the missing memory, or looks around, and
answers.

Without a handler, or when the handler refuses, the process ends with `EXIT_FAULT` (-1), after a
warning in the log. A thread told to exit, before the fault or while its handler had it, just ends
on its way back: the fault doesn't take the rest of the process with it.

The fault handler itself is `proc`'s, but fault endpoints belong to capabilities, which `proc`
doesn't know about. So `core/ipc` plugs in through `proc::set_fault_forwarder()`, the same way
`proc` plugs into the memory manager to find user address spaces.

## Keeping a process around

Code outside the tree that holds on to a process, a capability for example, takes a reference
with `retain()`. The process's memory stays until the last reference goes, however the process
ended. Such a holder may find it `Dead`, with no address space and nothing left to do to it.

The address space is borrowed separately with `acquire_address_space()`, and only goes once the
process is done and the last borrower gave it back. That's what lets a system call keep working on
a process's memory while the process ends on another CPU.

## Locks

Each process has a lock for its threads and its state. Parent and child links all change under one
lock for the whole tree. An exit touches three processes at once (the one leaving, its parent and
its children), and `wait_child()` looks at all the children. Per-process locks would need a lock
order nobody gets wrong. The tree lock is only taken when a process starts or ends, or someone
waits for one, so sharing it costs little.

## Fork

`fork()` makes a child with a copy of the parent's address space, private memory shared
copy-on-write, and starts one thread at an entry point.

`fork_here()` is the classic Unix fork: the child's thread carries on exactly where the calling
thread is, as a copy of it, and the call returns in both. The child gets copies of the caller's
memory, its CSpace (slot for slot, so every `CapId` names the same object), and the calling
thread's IPC buffer, FPU state, FS and GS bases and PKRU. Other threads aren't copied, and neither
are one-shot capabilities.

Both take a setup function that runs on the child's thread before it may run. That's the last
moment anything about the thread can be set up without racing it, and it's where the thread gets
its IPC context.

## Loading programs

`proc::elf` loads ELF64 executables. The image (a bootloader module, say) is only read: every
segment is copied into anonymous memory, which counts against the process's quota like any other.

What it accepts is deliberately narrow:

- Static executables only. Anything with a dynamic linker (`PT_INTERP`) is refused, since there's
  none to hand it to, and so is anything that needs code to run before it can, like IRELATIVE
  relocations.
- Position-independent executables are relocated, with relative relocations only, in RELA or RELR
  form. That's all a static PIE has.
- No memory is ever writable and executable at once. A segment that asks for both is refused, and
  so is an executable that wants an executable stack. `PT_GNU_RELRO` becomes read-only once
  relocations are done.

A position-independent image goes at a random 2 MiB-aligned address in the first 64 GiB above
4 MiB. Nothing is mapped until every program header has been checked, and anything mapped when a
later step fails is unmapped again.

User address spaces start handing out addresses at 256 GiB (`USER_SPACE_BASE`). That's low enough
for both regions of an address space to fit in the lower half, and high enough that null and the
addresses just above it never map anything.

The loader also reports the thread-local storage template (`.tdata` and `.tbss`), which user code
uses to set up TLS for each thread (see [user-runtime.md](user-runtime.md)). User space also runs
its own W^X static `ET_EXEC` loader (`user::rt::elf`, `user/libs/libproc/include/rt/elf.hpp`) and
`rt::ProcessBuilder` on top of `proc_create()`, `cap_create()`, `mem_map_object()`, and
`thread_spawn()` to start drivers and services from `initrd.tar`.

## Things that bite

- An exit request ends every wait a system call can leave a user thread in: IPC (a fault handler's
  call included), a sleep, and `wait_child()` (see [capabilities-and-ipc.md](capabilities-and-ipc.md),
  "Giving up on exit"). The kernel's own sleeps, like a daemon's back-off, aren't cut short.
- A thread whose fault endpoint only it serves waits for itself on its first fault, for good.
- `exit()` returns before the threads are gone. `wait_child()` on the parent is what says when they
  are.
- The thread returned by `spawn_thread()` must not be touched once it may have ended.
- `wait_child()` must be called from a thread that can sleep, normally one of the parent's own.
- `live_threads()` is out of date as soon as it's read.
- `wait_child()` can return while `kreaperd` is still finishing a batch, so tests that count
  reaped threads need to allow for that.

## Where to find it

| File | What's in it |
|---|---|
| `kernel/include/proc/process.hpp` | `Process`, the tree, exit and wait |
| `kernel/include/proc/elf.hpp` | the ELF loader and `spawn_from_elf()` |
| `kernel/include/core/ipc/object_cap.hpp` | `ProcessCap`, `ThreadCap` |
| `kernel/src/core/syscall/process.cpp` | the process system calls |
