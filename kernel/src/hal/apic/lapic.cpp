module;

#include <macros/static_call.hpp>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :pagemap_detail;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::hw::apic {
namespace detail {
struct LapicOps {
  static void eoi_xapic(const Lapic* self) noexcept {
    self->m_mmio.write<std::uint32_t>(std::to_underlying(Reg::Eoi), 0);
  }

  static void eoi_x2apic(const Lapic*) noexcept {
    write::msr(Lapic::LAPIC_BASE_MSR + (std::to_underlying(Reg::Eoi) >> 4), 0);
  }

  static void dispatch_icr_xapic(const Lapic* self, IcrSchema icr) noexcept {
    // In xAPIC mode the ICR is two registers. An interrupt that sends an IPI of its own between
    // the two writes would leave us with its destination, so keep interrupts out.
    constexpr std::uint32_t icr_low = std::to_underlying(Reg::IcrLow);
    constexpr std::uint32_t icr_high = std::to_underlying(Reg::IcrHigh);

    RFlags flags = irq::save();

    while (IcrSchema{self->m_mmio.read<std::uint32_t>(icr_low)}.get_delivery_status()) {
      pause();
    }

    self->m_mmio.write<std::uint32_t>(icr_high, (icr.get_destination() & 0xFFu) << 24);
    self->m_mmio.write<std::uint32_t>(icr_low, static_cast<std::uint32_t>(icr.raw()));

    irq::restore(flags);
  }

  static void dispatch_icr_x2apic(const Lapic*, IcrSchema icr) noexcept {
    // WRMSR to x2APIC registers isn't serializing (Intel SDM, "MSR Access in x2APIC Mode"), so
    // without the fences the IPI could overtake the stores its target is meant to see.
    constexpr std::uint32_t IA32_X2APIC_ICR = 0x830;
    asm volatile("mfence; lfence" ::: "memory");
    write::msr(IA32_X2APIC_ICR, icr.raw());
  }

  static void send_self_ipi_xapic(const Lapic* self, std::uint8_t vector) noexcept {
    self->send_ipi(DestinationShorthand::Self, vector);
  }

  static void send_self_ipi_x2apic(const Lapic*, std::uint8_t vector) noexcept {
    constexpr std::uint32_t IA32_X2APIC_SELF_IPI = 0x83F;
    asm volatile("mfence; lfence" ::: "memory");
    write::msr(IA32_X2APIC_SELF_IPI, vector);
  }

  static void set_timer_oneshot(const Lapic* self, std::uint64_t, std::uint64_t delay_ns) noexcept {
    std::uint64_t count = self->m_bus_scaler.ns_to_ticks(delay_ns) + 1;
    self->write(Reg::TimerInitCnt, Raw32Schema{static_cast<std::uint32_t>(
                                       std::min<std::uint64_t>(count, Lapic::MAX_TIMER_COUNT))});
  }

  static void set_timer_tsc_deadline(const Lapic*, std::uint64_t now_raw,
                                     std::uint64_t delay_ns) noexcept {
    std::uint64_t deadline = now_raw + drivers::SystemClock::scaler().ns_to_ticks(delay_ns) + 1;
    if (deadline == 0) [[unlikely]] {
      deadline = 1;  // Writing 0 disarms the TSC-deadline timer (Intel SDM).
    }

    write::msr(Lapic::TSC_DEADLINE_MSR, deadline);
  }

  static void stop_timer_oneshot(const Lapic* self) noexcept {
    self->write(Reg::TimerInitCnt, Raw32Schema{0});
  }

  static void stop_timer_tsc_deadline(const Lapic*) noexcept {
    write::msr(Lapic::TSC_DEADLINE_MSR, 0ull);
  }
};
}  // namespace detail

DEFINE_STATIC_CALL(lapic_eoi, detail::LapicOps::eoi_xapic);
DEFINE_STATIC_CALL(lapic_dispatch_icr, detail::LapicOps::dispatch_icr_xapic);
DEFINE_STATIC_CALL(lapic_send_self_ipi, detail::LapicOps::send_self_ipi_xapic);
DEFINE_STATIC_CALL(lapic_set_timer, detail::LapicOps::set_timer_oneshot);
DEFINE_STATIC_CALL(lapic_stop_timer, detail::LapicOps::stop_timer_oneshot);

std::uint64_t Lapic::calibrate_bus_frequency() const noexcept {
  std::uint64_t cached = s_calibrated_bus_hz.load(std::memory_order_acquire);
  if (cached != 0) {
    return cached;
  }

  std::uint64_t bus_hz = drivers::SystemClock::cached_apic_bus_hz();

  // Direct measurement against SystemClock.
  std::uint64_t sys_hz = drivers::SystemClock::scaler().freq_hz;
  if (bus_hz == 0 && sys_hz != 0) {
    using namespace klib::literals;

    write(Reg::TimerDivide, Raw32Schema{std::to_underlying(TimerDivide::Div1)});
    write(Reg::LvtTimer, LvtSchema{}.with_timer_mode(TimerMode::OneShot).with_masked());

    // Measure over 3 x 1ms windows against SystemClock::raw_ticks()
    constexpr auto sample_time = (1_ms).to_ns();
    auto window_ticks =
        std::max<std::uint64_t>(1, drivers::SystemClock::scaler().ns_to_ticks(sample_time));

    std::array<std::uint64_t, 3> samples{};
    for (std::uint64_t& sample : samples) {
      write(Reg::TimerInitCnt, Raw32Schema{0xFFFF'FFFFu});

      std::uint64_t sys_start = drivers::SystemClock::raw_ticks();
      std::uint32_t apic_start = get_timer_current_count();

      std::uint64_t sys_end = sys_start;
      while ((sys_end - sys_start) < window_ticks) {
        cpu_relax();
        sys_end = drivers::SystemClock::raw_ticks();
      }

      std::uint32_t apic_end = get_timer_current_count();
      std::uint64_t elapsed = sys_end - sys_start;

      if (apic_start <= apic_end || elapsed == 0) [[unlikely]] {
        sample = 0;
        continue;
      }

      auto numer = static_cast<std::uint128_t>(apic_start - apic_end) * sys_hz;
      sample = static_cast<std::uint64_t>((numer + elapsed / 2) / elapsed);
    }

    write(Reg::TimerInitCnt, Raw32Schema{0});
    std::ranges::sort(samples);
    bus_hz = samples[1] != 0 ? samples[1] : samples[2];
  }

  if (bus_hz != 0) {
    s_calibrated_bus_hz.store(bus_hz, std::memory_order_release);
  }

  return bus_hz;
}

void Lapic::initialize(memory::VirtualAddress mmio_base, bool prefer_x2apic) noexcept {
  m_mmio.set_base(mmio_base);

  const CpuInfo* cpu = percpu::self()->info;
  if (!cpu) {
    cpu = profile_manager.get_current();
  }

  m_caps.has_x2apic = cpu->has<Feature::X2APIC>();
  m_caps.has_tsc_deadline = cpu->has<Feature::TSC_DEADLINE>();

  if (cpu->vendor() == Vendor::Intel && cpu->has<Feature::MCA>()) {
    constexpr std::uint32_t IA32_MCG_CAP = 0x179;
    std::uint64_t mcg_cap = read::msr(IA32_MCG_CAP);
    m_caps.has_cmci = (mcg_cap & (1ull << 10)) != 0;
  }

  m_caps.has_amd_ext_apic = cpu->has<Feature::EXT_APIC>();

  BaseMsrSchema apic_base{read::msr(IA32_APIC_BASE)};
  if (apic_base.get_x2apic_enable() || (prefer_x2apic && m_caps.has_x2apic)) {
    // Two-step enable per Intel SDM Vol 3 §11.12.1: never transition directly from (0,0) to (1,1).
    if (!apic_base.get_global_enable()) {
      apic_base.set_global_enable();
      write::msr(IA32_APIC_BASE, apic_base.raw());
    }

    if (!apic_base.get_x2apic_enable()) {
      apic_base.set_x2apic_enable();
      write::msr(IA32_APIC_BASE, apic_base.raw());
    }

    m_mode = ApicMode::x2APIC;
    m_cached_id = read<IdSchema>(Reg::Id).get_x2apic_id();

    // Hardwired from the APIC ID: cluster in the upper half, one bit per CPU in the lower one.
    m_logical_id = read<LdrSchema>(Reg::Ldr).get_id();
  } else {
    apic_base.set_global_enable();
    write::msr(IA32_APIC_BASE, apic_base.raw());

    m_mode = ApicMode::xAPIC;
    m_cached_id = read<IdSchema>(Reg::Id).get_xapic_id();
    m_logical_id = 0;
  }

  auto ver = read<VersionSchema>(Reg::Version);
  m_caps.max_lvt_entry = ver.get_max_lvt_entry();
  m_caps.has_directed_eoi = ver.get_has_directed_eoi();
  if (m_caps.has_amd_ext_apic && ver.get_has_ext_apic_space()) {
    m_caps.amd_ext_lvt_count = read<AmdExtFeatureSchema>(Reg::AmdExtFeature).get_ext_lvt_count();
  }

  set_tpr(0);                       // Accept all interrupts
  write(Reg::Esr, Raw32Schema{0});  // Clear Error Status Register (Double-write for xAPIC)
  if (m_mode == ApicMode::xAPIC) {
    write(Reg::Esr, Raw32Schema{0});
  }

  auto mask_lvt = [this](Reg reg) { write(reg, read<LvtSchema>(reg).with_masked()); };
  mask_lvt(Reg::LvtTimer);
  mask_lvt(Reg::LvtLint0);
  mask_lvt(Reg::LvtLint1);
  mask_lvt(Reg::LvtError);
  if (m_caps.max_lvt_entry >= 4) mask_lvt(Reg::LvtPerf);
  if (m_caps.max_lvt_entry >= 5) mask_lvt(Reg::LvtThermal);
  if (m_caps.has_cmci && m_caps.max_lvt_entry >= 6) mask_lvt(Reg::LvtCmci);

  for (std::uint8_t i = 0; i < m_caps.amd_ext_lvt_count; ++i) {
    mask_lvt(static_cast<Reg>(std::to_underlying(Reg::AmdExtLvtBase) + i * 0x10u));
  }

  // Software enable
  constexpr auto svr = SvrSchema{}.with_apic_enable().with_vector(0xFF);
  write(Reg::Svr, svr);

  // Configure TSC-Deadline preference; skip the 3ms bus calibration spin when TSC-Deadline is used.
  m_use_tsc_deadline = m_caps.has_tsc_deadline &&
                       drivers::SystemClock::backend() == drivers::ClockBackend::InvariantTsc;

  if (!m_use_tsc_deadline) {
    std::uint64_t bus_hz = calibrate_bus_frequency();
    if (bus_hz != 0) {
      m_bus_scaler = drivers::FrequencyScaler{bus_hz};
    }
  } else if (std::uint64_t cached_hz = drivers::SystemClock::cached_apic_bus_hz(); cached_hz != 0) {
    m_bus_scaler = drivers::FrequencyScaler{cached_hz};
  }

  if (apic_base.get_bsp()) {
    using Ops = detail::LapicOps;
    bool is_x2apic = (m_mode == ApicMode::x2APIC);

    auto select_op = [](auto target, bool cond, auto on_true, auto on_false) {
      return patch::make_patch_op(target, cond ? on_true : on_false);
    };

    std::array ops{
        select_op(&lapic_eoi, is_x2apic, &Ops::eoi_x2apic, &Ops::eoi_xapic),
        select_op(&lapic_dispatch_icr, is_x2apic, &Ops::dispatch_icr_x2apic,
                  &Ops::dispatch_icr_xapic),
        select_op(&lapic_send_self_ipi, is_x2apic, &Ops::send_self_ipi_x2apic,
                  &Ops::send_self_ipi_xapic),
        select_op(&lapic_set_timer, m_use_tsc_deadline, &Ops::set_timer_tsc_deadline,
                  &Ops::set_timer_oneshot),
        select_op(&lapic_stop_timer, m_use_tsc_deadline, &Ops::stop_timer_tsc_deadline,
                  &Ops::stop_timer_oneshot),
    };

    (void)patch::StaticCallPatcher::patch(ops);
  }
}
}  // namespace kernel::hw::apic