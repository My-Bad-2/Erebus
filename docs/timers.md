# Time and timers

The kernel needs two things from the hardware here. It needs to know what time it is, for
deadlines and for measuring how long things take. And it needs to be woken at a given moment, for
timeouts, sleeps and the scheduler's time slices. The first is the clock, the second the timers.

## The clock

`drivers::SystemClock::now()` returns the time since boot in nanoseconds. It never goes backwards
and doesn't care about the wall-clock time of day.

It reads whichever counter is best on this machine:

| Source | When | Notes |
|---|---|---|
| invariant TSC | almost always | cheap to read, same rate on every CPU |
| HPET | no invariant TSC | slower to read |
| ACPI PM timer | no HPET either | slow, and only 24 bits wide on older chipsets |
| none | nothing usable | time doesn't advance |

The clock backend (`clock_raw_ticks`) is a `StaticCall` patched by `SystemClock::initialize()` and
`SystemClock::patch_static_calls()` to the chosen counter, so `now()` never branches on clock source.
The TSC's frequency comes from CPUID or model-specific registers when the CPU reports it, and is
measured against the HPET or the PM timer when it doesn't. Both `hw::read_tsc` and `clock_raw_ticks`
default to `MFENCE; RDTSC` (serializing on both Intel and AMD, since `LFENCE` is not guaranteed
serializing on all AMD CPUs without `DE_CFG[1]`), narrow to `LFENCE; RDTSC` on Intel CPUs without
`RDTSCP` (`hw::patch_static_calls()` / `SystemClock::patch_static_calls()`), and upgrade to `RDTSCP`
when supported. Either way the read waits for everything before it. Turning ticks into nanoseconds is
one 128-bit multiply and a shift (`FrequencyScaler`), with no division.

`spin_wait()` busy-waits for a while. It returns at once if there's no working clock, so it can't
hang a machine without one.

## Timers

A `Timer` calls a function at a deadline:

```cpp
hw::timer::Timer timeout{&on_timeout, &request};
timeout.start_after(5_ms);
...
timeout.cancel_sync();  // nothing runs after this, so `request` can go away
```

A `Timer` lives wherever its owner puts it, in a struct or on the stack, and holds everything it
needs. So starting one can't fail, and works from anywhere, interrupt handlers included. The
callback runs in interrupt context on the CPU the timer was started on, with interrupts off. It may
start and cancel timers and wake threads, but it must not sleep, and it should be quick, since the
CPU's other timers are waiting.

A timer can be started, restarted and cancelled from any CPU at any moment, even from its own
callback, and all of these may race with each other and with the timer going off. The one rule is
about going away: the owner must call `cancel_sync()` before freeing the timer. `cancel()` alone
only stops a timer that hasn't started running. Its callback may still be running on another CPU
when it returns.

For something periodic, the callback calls `forward(period)` and returns `TimerAction::Restart`.
The new deadline is computed from the old one, not from the time now, so the timer doesn't drift
however late each callback runs.

### One queue and one hardware timer per CPU

Every CPU has a `TimerQueue` in its per-CPU area, sorted by deadline in an AVL tree, and one
hardware timer, programmed for whatever is due first.

The hardware timer is the local APIC's, in one of two modes. Which one a machine has doesn't
depend on the vendor, so the code only asks CPUID:

- TSC deadline: an absolute TSC value, accurate to under a nanosecond. Most recent Intel parts have
  it. Some AMD parts don't, a Zen 4 Ryzen 5 8645HS for one.
- One-shot countdown: a 32-bit count from the APIC's own clock, whose rate is measured at boot. Its
  range is limited, so a far-off deadline is reached in several legs, which nobody notices.

Both keep running in the C1 sleep state, and the idle loop never goes deeper.

### Writing the hardware as little as possible

In a VM, every write to the timer is an exit to the hypervisor. Most timers are timeouts, and most
timeouts get cancelled. So the hardware is only touched when a timer becomes the first to expire.
Cancelling the first timer leaves the hardware armed: it goes off for nothing and finds out what's
next then. One wasted interrupt usually saves many writes.

The exception is a CPU about to go idle. An interrupt that wakes it for nothing costs more than a
write, so `prepare_for_idle()` moves the hardware to the real next deadline, or stops it if nothing
is waiting.

`start_at()` takes an optional slack: how late the callback may run if that saves an interrupt.
Timers close to each other then share one.

### Never early, and sometimes exact

Deadlines are in clock nanoseconds and are never rounded to a tick. Two things stand between a
deadline and the callback running at that moment.

First, converting a deadline to hardware units. That's done from the time left, not the time since
boot, because the conversion factors are rounded, and an error that grows with uptime would reach
about 20 µs after a day at 3 GHz. Conversions round up, so a timer is late, never early.

Second, interrupts take time to arrive: under a microsecond in a good case, much longer if the CPU
was asleep or a hypervisor is in the way. A timer with `TimerPrecision::Exact` goes off early by
the latency the CPU has been seeing, then spins on the TSC for the rest. That costs CPU time with
interrupts off on every expiry, so it's opt-in. The result is usually within a few tens of
nanoseconds.

The latency estimate (`LatencyEstimator`) works like TCP's round-trip estimate, for the same
reason: it wants a number that's rarely too low without being far too high, from noisy samples. It
keeps moving averages of the latency and of its variation, and adds a few variations on top.
Samples above 50 µs are something else keeping interrupts off and are ignored. 50 µs is also the
longest an exact timer ever spins.

## Things that bite

- Never free a timer that might still be running. Call `cancel_sync()` first.
- `cancel_sync()` from inside the timer's own callback is the same as `cancel()`, since it can't
  wait for itself.
- Don't call `cancel_sync()` with interrupts off if the callback might wait for this CPU.
- A callback that sleeps or takes long holds up every other timer on its CPU.
- A `TimerQueue` that isn't attached to a CPU only moves when `expire()` is called. Tests use that
  to run timers at made-up times.

## Where to find it

| File | What's in it |
|---|---|
| `kernel/include/drivers/clock.hpp` | `SystemClock`, `FrequencyScaler` |
| `kernel/src/drivers/clock/` | TSC, HPET and PM timer backends |
| `kernel/include/hal/timer/timer.hpp` | `Timer`, `TimerQueue`, `LatencyEstimator` |
| `kernel/include/hal/timer/calibration.hpp` | measuring the TSC and APIC timer rates |
| `kernel/include/hal/apic/lapic.hpp` | the hardware timer itself |
