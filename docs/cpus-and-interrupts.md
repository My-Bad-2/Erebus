# CPUs and interrupts

This part of the kernel deals with the processor itself. It starts the other CPUs, gives each one
a place for its own data, lets CPUs ask each other to do things, and makes sure every interrupt
and exception reaches the code that handles it. It also owns the FPU registers and the way into
user mode.

## Every CPU gets a small number

Hardware names a CPU by its APIC ID. Those are 32 bits wide and can have gaps, which makes them
bad array indexes. So every CPU the kernel runs on also gets a dense ID: the bootstrap processor
(BSP) is 0, and the others (application processors, or APs) follow in the order the bootloader
lists them.

Everything per CPU in the kernel (page caches, slab caches, PCID tables, IPI inboxes) is a plain
array indexed by that ID. APIC IDs never leave the SMP code and the APIC driver.

The limits are generous on purpose:

| Limit | Value | Why |
|---|---|---|
| `MAX_CPUS` | 65536 | far past the largest machines (Linux stops at 8192), while a CPU number still fits in the 16 bits a `QSpinlock` packs it into |
| `MAX_NUMA_NODES` | 4096 | some per-node tables grow with the square of the node count, so this mostly guards against firmware that invents nodes |

CPUs the firmware reports past the limit are never started.

### Starting the other CPUs

The bootloader (Limine) has already woken every AP and parked it in a loop. The BSP builds each
AP's per-CPU area, then writes the address of `ap_entry` into the AP's mailbox, and the AP jumps
there. An AP that isn't online within 5 seconds is marked `Failed` and never used again. If it
does wake up later, it parks itself.

```text
  Offline --start--> Booting --ready--> Online
                        |                  |
                     timeout          panic stop
                        v                  v
                      Failed            Stopped
```

Only an `Online` CPU takes interrupts and IPIs. `smp::initialize()` returns once every AP is online
or has timed out.

`set_ap_main()` hands the APs something to run before they go idle. The test kernel uses it to
put every CPU to work on multi-CPU tests.

## Each CPU's own data

Each CPU has a `PerCpu`, and its GS base points at it. Reading the current CPU's ID, its current
thread or its run queue is then a single GS-relative load, with no lookup at all. The BSP's area
is static. The BSP builds each AP's area before starting it.

What's in there, roughly:

| Field | What it's for |
|---|---|
| `curr_thread` | the thread this CPU is running |
| `runqueue`, `timers`, `dpcs` | the scheduler's queue, the timer queue, and deferred calls |
| `context` | nesting counters: preemption disabled, in an interrupt, and so on |
| `rcu_reader` | how deep this CPU is in RCU read sections, read by other CPUs |
| `qnodes` | queue nodes for `QSpinlock` waiters, one per nesting level |
| `syscall_stack`, `syscall_scratch`, `user_gs_base` | what the SYSCALL entry needs |
| `pcid_manager`, `lapic` | PCIDs in use, and the local APIC |
| `vectors` | this CPU's dynamic interrupt vectors and their handlers |

Fields that other CPUs write (queue nodes, vectors) get cache lines of their own, so they don't
slow down the fields the owner keeps writing.

Data that belongs to a NUMA node as a whole goes in that node's `PerNumaNode`, in that node's
memory. Keeping data in per-CPU and per-node areas, and not in global tables indexed by ID, puts
it on the right cache lines and in the right memory, and costs nothing for CPUs a machine doesn't
have.

`percpu::runqueue()` and `percpu::timers()` only stay the current CPU's while preemption is off. A
thread that moves to another CPU halfway through would be holding someone else's.

### Asking a CPU to look again

Two flags (asynchronous system traps, or ASTs) tell a CPU it has something to do as soon as it can:

- `AST_NEED_RESCHED`: the scheduler wants to look at what this CPU runs.
- `AST_DPC_PENDING`: deferred calls are waiting (see [scheduler.md](scheduler.md)).

Every interrupt and every `preempt_enable()` checks them on the way out, which is a single load.
`preempt_enable()` has to check too: otherwise a wakeup that came in while preemption was off
would wait for the next interrupt, which might be a long way off.

## What kind of CPU is this?

Reading CPUID is slow, especially in a VM, where every CPUID traps to the hypervisor. Every core of
the same model gives the same answers, so `CpuProfileManager` decodes CPUID once per kind of core.
That's one profile on ordinary machines and two on hybrid ones (performance and efficiency
cores). Code that asks often uses `PerCpu::info`, which points at the profile.

Generic paths run on the `x86-64-v2` baseline (`HLT`, `xAPIC`, APIC one-shot countdown timer,
`FXSAVE`, MSR `FS`/`GS` base, `IRET`, `CLFLUSH`, `MFENCE + RDTSC`—with `hw::patch_static_calls()`
narrowing to `LFENCE + RDTSC` on Intel without `RDTSCP`). When newer features exist
(`MONITOR/MWAIT`, `WAITPKG`, `x2APIC`, TSC deadline, `FSGSBASE`, `XSAVE*`, `CLFLUSHOPT`/`CLWB`,
`FRED`, `SMAP`, `PKU`, `AMX`/`XFD`), CPUID and MSRs detect them at boot and `StaticCall` dispatches
each site to the best implementation (see [boot.md](boot.md)). For idling, bare metal with MWAIT
watches a memory word so a store wakes the CPU without an IPI, while VMs use HLT. That's why
`kick_idle_cpu()` is disabled (`ret`) under MWAIT: the store already did the job. It also means
`kick_idle_cpu()` can only wake a CPU for that word. `ipi::send_reschedule()` is for everything
else.

## CPUs calling each other

TLB shootdowns, timer reprogramming and a few other jobs need code to run on another CPU. The IPI
module does this as a function call:

```cpp
// Run flush_one(&range) on every other online CPU and wait for all of them.
hw::ipi::call_others(flush_one, &range, hw::ipi::Wait::Yes);
```

How it works:

- Every CPU has an inbox, a bounded lock-free queue of call requests. Any number of CPUs can post.
  Only the owner takes requests out.
- A call to many CPUs is one request posted to every target. Each target counts it down when done,
  so the caller waits on one counter.
- An inbox has a "kicked" flag. Whoever sends the IPI sets it, and the target clears it before
  emptying the inbox. A sender that finds it set skips its own IPI, since one is already on the way.
- IPIs go out as cheaply as the hardware allows: one "all but self" IPI when every CPU is targeted,
  one x2APIC logical IPI per cluster of up to 16 CPUs otherwise, plain physical IPIs in xAPIC mode.
- A CPU that waits for anything here keeps emptying its own inbox meanwhile. Two CPUs calling each
  other at the same moment, even with interrupts off, both get their answers.

The "all but self" shorthand is only used when every CPU the firmware reported is online. It would
otherwise also reach CPUs still parked in the bootloader.

A called function runs on the target in interrupt context with interrupts off. It may take
spinlocks and make calls of its own, but it mustn't sleep, and it should be short, because the
target does nothing else meanwhile.

With `Wait::Yes` the argument may live on the caller's stack. With `Wait::No` the caller returns
right away and has no way to know when the targets are done, so the argument has to be static
data, or nothing.

## Interrupts and exceptions

### Vectors

x86 numbers every interrupt and exception from 0 to 255. Erebus splits the range like this:

```text
  0x00-0x1F  CPU exceptions (#PF, #GP, ...)
  0x20-0x3F  fixed: named by whoever asks (an IOAPIC pin, a test)
  0x40-0xBF  dynamic: handed out per CPU, mostly to MSIs
  0xC0-0xEF  fixed: named by whoever asks
  0xF0-0xFF  the kernel's own (IOMMU fault 0xF0, call IPI 0xFC, reschedule IPI 0xFD,
             APIC timer 0xFE, spurious 0xFF)
```

The kernel's own vectors sit at the top because the local APIC delivers higher vectors first, so
device interrupts never hold them up.

Dynamic vectors exist because a vector only means something on the CPU it's delivered to. The
same number on two CPUs is two different interrupts with two handlers, so a machine gets 128
dynamic vectors per CPU, not 128 in total. MSIs don't care which vector they get, so they come
from here (`InterruptManager::allocate_vectors()`). A device with several MSI messages tells them
apart by the low bits of the vector, so a block of vectors is always aligned to its size (up to
32), and one registration covers the whole block.

### Finding the handler

Every interrupt looks up its handler, on every CPU at once, while handlers only come and go a few
times per boot. So looking up takes no lock. A vector's handlers are a list that interrupts walk
inside an RCU read section (see [synchronization.md](synchronization.md)). Changes take a lock no
interrupt ever touches.

The caller owns each `InterruptRegistration` and has to keep it in place from `register_handler()`
until `unregister_handler()` returns. Unregistering waits a grace period, so every call already
running is finished when the caller gets the registration back.

Interrupt handlers run inside the read section, which is what lets `unregister_handler()` wait for
them. Exception handlers run after it, because a page fault may sleep. That's also why exception
handlers can't be taken off again.

On the way out of an interrupt, the CPU checks the AST flags. If a reschedule or deferred call is
pending, it runs right there, on top of the interrupted thread's stack. The interrupted code
carries on later, when the thread is picked again.

### Faults in user code

A fault in the kernel is a kernel bug and stops the machine. A fault in user code only ends that
code. Whatever was set with `set_user_fault_handler()` deals with it on the faulting thread: it
offers the fault to the thread's fault endpoint, and ends the process if nobody fixes it (see
[processes.md](processes.md)). Machine checks and double faults never go there, since nothing a
user did caused them.

### FRED or the IDT

Newer CPUs have FRED (flexible return and event delivery), a simpler way into and out of the
kernel. Erebus uses it when the CPU has it, and the classic IDT otherwise.

Some events can't trust the stack they arrive on: NMIs, double faults and machine checks. With the
IDT, each gets its own stack through the TSS's IST slots (1, 2 and 3), so an NMI arriving during a
machine check doesn't overwrite the machine check's frame. With FRED, they share one critical stack.
Each IST stack keeps 16 bytes free above the frame, holding the CPU's `PerCpu` pointer. These events
can arrive anywhere, even between SWAPGS and the return to ring 3, where the saved CS says nothing
about which GS base is loaded. So their shared entry compares the GS base with that pointer, puts
the kernel's in for the handler if they differ, and the user's back afterwards.

### The I/O APIC and level-triggered interrupts

Legacy device lines (GSIs) come in through I/O APICs. `IoApicManager` masks the old 8259 PICs and
learns every I/O APIC and ISA override from the MADT. `route_direct_gsi()` sends a line to a vector
on one CPU. With interrupt remapping on (see [devices.md](devices.md)), the line points
at an IOMMU table entry, so any APIC ID works and nothing but this I/O APIC can raise the
interrupt. Without remapping, the entry names the CPU directly, in 8 bits.

Machines with more than 256 CPUs normally have interrupt remapping, but VMs often don't. KVM
offers a way around it, the extended destination ID (`KVM_FEATURE_MSI_EXT_DEST_ID`): it reads 7
more destination bits from places a plain entry leaves unused, bits 49-55 of an I/O APIC entry
and bits 5-11 of an MSI address. Where the hypervisor says so, the kernel fills them in and can
name APIC IDs up to 32767 (`apic::max_direct_destination()`, `apic::msi_address()`). Elsewhere,
an APIC ID above 255 can only be reached with remapping.

A level-triggered line has to be acknowledged at the I/O APIC too, or it never fires again. An I/O
APIC with an EOI register is told directly. An older one only hears the local APIC's broadcast EOI,
which carries the vector. When an IOMMU put its own entry index in the redirection entry (AMD-Vi
does), that broadcast misses, so the kernel clears the pin the way the datasheet allows: by
switching it to edge-triggered for a moment. Local APICs only stop broadcasting EOIs when every I/O
APIC has an EOI register.

## The local APIC

Each CPU's local APIC sends and receives IPIs and runs that CPU's timer. Erebus uses x2APIC mode
(registers through MSRs) when the CPU has it, and xAPIC mode (memory-mapped registers) on the
`x86-64-v2` baseline. `Lapic` initializes `lapic_eoi`, `lapic_dispatch_icr`, `lapic_send_self_ipi`,
`lapic_set_timer`, and `lapic_stop_timer` via `StaticCall` so every hot-path APIC operation is a
direct call with no mode or timer-type branch.

Writes to x2APIC MSRs aren't serializing, so without a fence an IPI could overtake the stores the
target is meant to see. In x2APIC mode `dispatch_icr()` fences before every IPI. In xAPIC mode
the command register is two registers, so it keeps interrupts out between the two writes.

The timer runs in one of two modes: TSC deadline (fire at an absolute TSC value) where the CPU has
it, and the APIC's countdown otherwise. `set_timer()` rounds up, so it never fires early. Neither
mode can be told to fire "now", but a deadline already in the past fires straight away.
`disarm_timer()` masks the timer and clears its count, because a masked timer alone can still fire
on some CPUs (AMD erratum 411, and some Intel parts).

## The FPU

The kernel is built with `-mgeneral-regs-only`. Outside an `FpuGuard`, it never touches the FPU,
SSE or AVX registers, so whatever they hold belongs to the running thread. Threads have to ask for
an FPU (see [scheduler.md](scheduler.md)).

Saving those registers is more complicated than it sounds, because the save format depends on the
CPU:

| Instruction | Format |
|---|---|
| XSAVES, XSAVEC | compacted: only the parts being saved take room |
| XSAVE, XSAVEOPT | standard: CPUID fixes the offset of every part (Intel and AMD differ) |
| FXSAVE | just the 512-byte legacy region, on CPUs without XSAVE |

So a save area's size and layout can't be constants. The BSP works them out at boot, and the
`save`, `saves`, `restore`, and `restores` static calls upgrade from the `FXSAVE`/`FXRSTOR` baseline
through `XSAVE`, `XSAVEOPT`, `XSAVEC`, and `XSAVES`/`XRSTORS` (`XSS` + `XSAVEC`). `area_size()` and
`init_area()` are how the rest of the kernel gets at them.

AMX is the exception. Its 8 KiB of tile data would make every save area huge for the sake of very
few threads, so only threads that asked for it save it. Everyone else runs with tile data disabled
through IA32_XFD, so touching it raises `#NM`. Tile configuration can't be disabled that way, so its
64 bytes are saved for everyone.

## Going to user mode

The only way into ring 3 is a return from an interrupt, real or made up. `hal::user::enter()` builds
the frame such a return expects and takes it. `resume()` does the same with every register filled
in, which is how a forked thread carries on where its parent was.

A few hazards shape the details:

- User code can't map the last page of the lower half. Code there could end with a SYSCALL whose
  return address is the first non-canonical one, and returning there faults in ring 0 on Intel,
  with the user's GS already loaded.
- User flags are filtered through `user_rflags()`: arithmetic flags, TF, DF, AC and ID only. Never
  IOPL, NT, RF or VM.
- User code can set RFLAGS.AC, which turns SMAP off. An interrupt from ring 3 doesn't clear it, so
  the kernel does (`clear_ac()`, patched via `clear_ac` to `CLAC` on SMAP or a NOP on `x86-64-v2`).
- Return to user mode (`enter()` / `resume()`) dispatches `ERETU` on FRED or `IRET` on the
  baseline, and `read_pkru` dispatches `RDPKRU` on PKU or returns `0`.
- With `CR4.FSGSBASE` on (and FRED disabled), user GS base reads and writes dispatch through
  `read_user_gs_base` / `write_user_gs_base` (`RDGSBASE`/`WRGSBASE` via `StaticCall`, falling back
  to MSRs on `x86-64-v2`), and `FSGSBASE` also covers `FS` base saves across switches. User code can
  always change PKRU, so a switch away from a user thread reads `FS`, `GS`, and PKRU back.

## Device registers

`hw::mmio::read<T>()`, `hw::mmio::write<T>()`, `hw::pmio::read<T>()`, and `hw::pmio::write<T>()`
(plus the `MmioResource`, `PmioResource`, and `IoResource` wrappers in `kernel/include/hal/io.hpp`)
access device registers. Device memory is mapped uncacheable, and x86 neither reorders nor
speculates uncacheable accesses, so they need no fence. `hw::mmio::write_barrier()` (`sfence`),
`read_barrier()` (`lfence`), and `full_barrier()` (`mfence`) handle write-combining buffers or
explicit ordering when needed, and `hw::cache_flush_range()` upgrades `CLFLUSH` to `CLFLUSHOPT` or
`CLWB` via `StaticCall`.

## When things go wrong

`panic_halt()` stops every other CPU with an NMI and halts. Only the first CPU to panic does the
stopping. One that loses the race parks itself, so two CPUs panicking at once can't stop each
other halfway.

## Things that bite

- A function called through `ipi::call()` runs with interrupts off and must not sleep.
- `Wait::No` with an argument on the stack is a use-after-return.
- The same dynamic vector number on two CPUs is two different interrupts.
- An `InterruptRegistration` must not move or die while registered.
- `kick_idle_cpu()` only wakes a CPU whose watched word changed. Use `send_reschedule()` for
  anything else.
- Don't hold on to `percpu::runqueue()` or `percpu::timers()` with preemption on.
- `wait_for_interrupt()` must be called with interrupts off, after checking the condition. STI
  only takes effect after the next instruction, which is what closes the gap.

## Where to find it

| File | What's in it |
|---|---|
| `kernel/include/hal/smp/smp.hpp`, `kernel/src/hal/smp/smp*.cpp` | CPU IDs, the registry, AP startup, MADT/SRAT helpers, panic stop |
| `kernel/include/hal/smp/percpu.hpp` | `PerCpu`, AST flags, preemption and RCU counters |
| `kernel/include/hal/smp/ipi.hpp` | cross-CPU calls |
| `kernel/include/hal/smp/cpu_info.hpp` | CPUID profiles |
| `kernel/include/hal/smp/gdt.hpp` | GDT, TSS and IST stacks |
| `kernel/include/hal/interrupts/interrupt_manager.hpp` | vectors and handlers |
| `kernel/include/hal/interrupts/dynamic_vectors.hpp` | per-CPU dynamic vectors |
| `kernel/include/hal/interrupts/interrupts.hpp` | FRED and IDT entry, the register frame |
| `kernel/include/hal/apic/apic.hpp`, `lapic.hpp` | APIC destination helpers, the local APIC, IPIs and its timer |
| `kernel/include/hal/apic/ioapic.hpp` | I/O APICs and GSI routing |
| `kernel/include/hal/fpu.hpp` | FPU, save areas, AMX |
| `kernel/include/hal/user.hpp` | entering user mode |
| `kernel/include/hal/hal.hpp` | interrupt flags, idling, CPU features |
| `kernel/include/hal/io.hpp` | device register access |
