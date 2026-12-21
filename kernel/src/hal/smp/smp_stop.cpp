module erebus.kernel;

import erebus.base;
import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :percpu;
import :priv_smp;
import :sched_core;
import :thread;
import :vm;

namespace kernel::hw::smp {
namespace {
using namespace klib::literals;
using detail::g_cpus;
using detail::g_online_mask;

constexpr auto STOP_TIMEOUT = 100_ms;

std::atomic g_stopper{INVALID_CPU};
std::atomic g_stopped{0u};

[[noreturn]] void park_stopped(std::uint32_t cpu) noexcept {
  irq::disable();

  // NMIs can still wake the halted CPU and bring it back here.
  if (g_cpus[cpu].state.exchange(CpuState::Stopped, std::memory_order_acq_rel) !=
      CpuState::Stopped) {
    g_online_mask[cpu / 64].fetch_and(~(1ul << (cpu % 64)), std::memory_order_relaxed);
    g_stopped.fetch_add(1, std::memory_order_release);
  }

  dead_loop();
}
}  // namespace

void stop_other_cpus() noexcept {
  // Nothing else runs before the registry exists, and GS may not even be set up yet.
  if (!g_cpus) {
    return;
  }

  std::uint32_t me = percpu::id();
  std::uint32_t expected = INVALID_CPU;
  if (!g_stopper.compare_exchange_strong(expected, me, std::memory_order_acq_rel)) {
    if (expected == me) {
      return;  // a second panic while stopping
    }

    // Someone else is stopping the kernel. Its NMI is on the way; save it the trouble.
    park_stopped(me);
  }

  std::uint32_t others = 0;
  for_each_online([&others, me](std::uint32_t cpu) { others += cpu != me; });
  if (others == 0) {
    return;
  }

  const apic::Lapic& lapic = percpu::lapic();
  if (all_online()) {
    lapic.send_ipi(apic::DestinationShorthand::AllExcludingSelf, 0, apic::DeliveryMode::NMI);
  } else {
    for_each_online([&lapic, me](std::uint32_t cpu) {
      if (cpu != me) {
        lapic.send_ipi(g_cpus[cpu].apic_id, 0, apic::DeliveryMode::NMI);
      }
    });
  }

  if (!detail::spin_until([others] { return g_stopped.load(std::memory_order_acquire) >= others; },
                          STOP_TIMEOUT)) {
    utils::logger::error("SMP: {} of {} CPUs did not stop\n",
                         others - g_stopped.load(std::memory_order_relaxed), others);
  }
}

bool handle_stop_nmi() noexcept {
  std::uint32_t stopper = g_stopper.load(std::memory_order_acquire);
  if (stopper == INVALID_CPU || !g_cpus) {
    return false;
  }

  std::uint32_t me = percpu::id();
  if (stopper == me) {
    return false;
  }

  park_stopped(me);
}
}  // namespace kernel::hw::smp
