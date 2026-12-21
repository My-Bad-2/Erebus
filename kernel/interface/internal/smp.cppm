export module erebus.kernel:priv_smp;

export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
import erebus.base;
import std;

export namespace kernel::hw::smp::detail {
extern std::uint32_t g_possible;
extern std::uint32_t g_reported;

// Spins until `done()` or until timeout has passed. Without a calibrated clock the timeout
// becomes a generous spin count instead, so a broken clock delays the boot but does not hang it.
template <typename Pred>
bool spin_until(Pred&& done, klib::Duration timeout) noexcept {
  if (drivers::SystemClock::scaler().freq_hz == 0) [[unlikely]] {
    for (std::uint64_t spins = 0; spins < (1ul << 30); ++spins) {
      if (done()) {
        return true;
      }

      pause();
    }

    return done();
  }

  klib::TimePoint deadline = drivers::SystemClock::now() + timeout;
  while (!done()) {
    if (drivers::SystemClock::now() > deadline) {
      return done();
    }

    cpu_relax();
  }

  return true;
}

void assign_numa_nodes() noexcept;
void assign_nmi_sources() noexcept;
[[nodiscard]] bool fadt_forces_physical_destinations() noexcept;
}  // namespace kernel::hw::smp::detail
