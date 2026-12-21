module;

#include <macros/static_call.hpp>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::hw {
namespace {
bool g_fsgsbase = false;
std::size_t g_clflush_size = 64;

void idle_generic(const std::atomic<std::uint32_t>* work) noexcept {
  irq::disable();
  if (work->load(std::memory_order_acquire) == 0) wait_for_interrupt();
  irq::enable();
}

void idle_mwait(const std::atomic<std::uint32_t>* work) noexcept {
  irq::disable();

  // Address in RAX, no extensions (ECX) or hints (EDX).
  asm volatile("monitor" : : "a"(work), "c"(0), "d"(0) : "memory");

  // Re-check once the monitor is armed: a store that landed before it would not wake us.
  if (work->load(std::memory_order_acquire) == 0) {
    // C1 (EAX = 0). ECX bit 0 lets a masked interrupt end the wait; it is taken right after the
    // STI below.
    asm volatile("mwait" : : "a"(0), "c"(1) : "memory");
  }

  irq::enable();
}

enum class CacheFlushMode { Clflush, Clflushopt, Clwb };

template <CacheFlushMode Mode>
[[gnu::always_inline]] void flush_range_impl(const void* addr, std::size_t size) noexcept {
  if (size == 0) {
    return;
  }

  std::size_t line = g_clflush_size;

  auto start = reinterpret_cast<std::uintptr_t>(addr);
  auto end = start + size;
  if (end < start) {
    return;
  }

  for (auto cur = start & ~(line - 1); cur < end; cur += line) {
    if constexpr (Mode == CacheFlushMode::Clwb) {
      asm volatile("clwb (%0)" : : "r"(cur) : "memory");
    } else if constexpr (Mode == CacheFlushMode::Clflushopt) {
      asm volatile("clflushopt (%0)" : : "r"(cur) : "memory");
    } else {
      asm volatile("clflush (%0)" : : "r"(cur) : "memory");
    }
  }

  if constexpr (Mode == CacheFlushMode::Clflush) {
    asm volatile("mfence" ::: "memory");
  } else {
    asm volatile("sfence" ::: "memory");
  }
}

void flush_clflush(const void* addr, std::size_t size) noexcept {
  flush_range_impl<CacheFlushMode::Clflush>(addr, size);
}

void flush_clflushopt(const void* addr, std::size_t size) noexcept {
  flush_range_impl<CacheFlushMode::Clflushopt>(addr, size);
}

void flush_clwb(const void* addr, std::size_t size) noexcept {
  flush_range_impl<CacheFlushMode::Clwb>(addr, size);
}
}  // namespace

namespace detail {
std::uint64_t read_tsc_mfence() noexcept {
  std::uint32_t low, high;
  // MFENCE serializes on both Intel and AMD (LFENCE is not serializing on all AMD CPUs unless MSR
  // DE_CFG[1] is set).
  asm volatile("mfence; rdtsc" : "=a"(low), "=d"(high) : /* No Input */ : "memory");
  return (static_cast<std::uint64_t>(high) << 32) | static_cast<std::uint64_t>(low);
}

std::uint64_t read_tsc_lfence() noexcept {
  std::uint32_t low, high;
  asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : /* No Input */ : "memory");
  return (static_cast<std::uint64_t>(high) << 32) | static_cast<std::uint64_t>(low);
}

std::uint64_t read_tsc_rdtscp() noexcept {
  std::uint32_t low, high;
  asm volatile("rdtscp" : "=a"(low), "=d"(high) : /* No Input */ : "rcx", "memory");
  return (static_cast<std::uint64_t>(high) << 32) | static_cast<std::uint64_t>(low);
}
}  // namespace detail

DEFINE_STATIC_CALL(read_tsc, detail::read_tsc_mfence);
REGISTER_STATIC_CALL_ALT(read_tsc, detail::read_tsc_rdtscp, Feature::RDTSCP);

void tpause(std::uint32_t state, std::uint64_t delay) noexcept {
  std::uint32_t low, high;
  asm volatile("rdtsc" : "=a"(low), "=d"(high) : : "memory");
  auto target_tsc =
      ((static_cast<std::uint64_t>(high) << 32) | static_cast<std::uint64_t>(low)) + delay;
  auto target_hi = static_cast<std::uint32_t>(target_tsc >> 32);
  auto target_lo = static_cast<std::uint32_t>(target_tsc & 0xFFFFFFFF);

  asm volatile("tpause %2" : : "a"(target_lo), "d"(target_hi), "r"(state & 1u) : "cc", "memory");
}

DEFINE_STATIC_CALL(cpu_relax_impl, pause);
REGISTER_STATIC_CALL_ALT(cpu_relax_impl, tpause, Feature::WAITPKG);

// The two go together: whatever makes cpu_idle() use MWAIT is what makes the kick unnecessary. The
// IPI is the default, as being woken once too often is a good deal better than not being woken.
// MWAIT with ECX=1 (break on interrupt while IF=0) requires MWAIT_EXT + IBE to avoid #GP.
DEFINE_STATIC_CALL(cpu_idle, idle_generic);
REGISTER_STATIC_CALL_ALT(cpu_idle, idle_mwait, Feature::MONITOR, Feature::MWAIT_EXT, Feature::IBE,
                         !Feature::HYPERVISOR);

DEFINE_STATIC_CALL(kick_idle_cpu, ipi::send_reschedule);
DISABLE_STATIC_CALL_ON_FEATURE(kick_idle_cpu, Feature::MONITOR, Feature::MWAIT_EXT, Feature::IBE,
                               !Feature::HYPERVISOR);

DEFINE_STATIC_CALL(cache_flush_range, flush_clflush);
REGISTER_STATIC_CALL_ALT_PRIO(cache_flush_range, flush_clflushopt, 100, Feature::CLFLUSHOPT);
REGISTER_STATIC_CALL_ALT_PRIO(cache_flush_range, flush_clwb, 200, Feature::CLWB);

namespace read {
namespace {
std::uint64_t read_gs() noexcept { return msr(MSR_IA32_GS_BASE); }
std::uint64_t rdgsbase() noexcept {
  std::uint64_t base;
  asm volatile("rdgsbase %0"
               : "=r"(base)
               : /* No input */
               : /* No Clobber */);
  return base;
}

std::uint64_t read_fs() noexcept { return msr(MSR_IA32_FS_BASE); }
std::uint64_t rdfsbase() noexcept {
  std::uint64_t base;
  asm volatile("rdfsbase %0"
               : "=r"(base)
               : /* No input */
               : /* No Clobber */);
  return base;
}
}  // namespace

DEFINE_STATIC_CALL(read_gs_base, read_gs);
REGISTER_STATIC_CALL_ALT(read_gs_base, rdgsbase, Feature::FSGSBASE);

DEFINE_STATIC_CALL(read_fs_base, read_fs);
REGISTER_STATIC_CALL_ALT(read_fs_base, rdfsbase, Feature::FSGSBASE);
}  // namespace read

namespace write {
namespace {
void write_gs(std::uint64_t base) noexcept { msr(MSR_IA32_GS_BASE, base); }
void wrgsbase(std::uint64_t base) noexcept {
  asm volatile("wrgsbase %0"
               : /* No Output */
               : "r"(base)
               : "memory");
}

void write_fs(std::uint64_t base) noexcept { msr(MSR_IA32_FS_BASE, base); }
void wrfsbase(std::uint64_t base) noexcept {
  asm volatile("wrfsbase %0"
               : /* No Output */
               : "r"(base)
               : "memory");
}
}  // namespace

DEFINE_STATIC_CALL(gs_base, write_gs);
REGISTER_STATIC_CALL_ALT(gs_base, wrgsbase, Feature::FSGSBASE);

DEFINE_STATIC_CALL(fs_base, write_fs);
REGISTER_STATIC_CALL_ALT(fs_base, wrfsbase, Feature::FSGSBASE);
}  // namespace write

void initialize() noexcept {
  const CpuInfo* cpu = profile_manager.get_current();
  g_fsgsbase = cpu->has<Feature::FSGSBASE>();
  if (std::size_t cl = cpu->clflush_size(); cl != 0) {
    g_clflush_size = cl;
  }
  initialize_secondary();
}

void initialize_secondary() noexcept {
  if (g_fsgsbase) {
    write::cr4(read::cr4().with_fsgsbase());
  }
}

void patch_static_calls() noexcept {
  const CpuInfo* cpu = profile_manager.get_current();
  if (!cpu->has<Feature::RDTSCP>() && cpu->vendor() == Vendor::Intel) {
    std::array ops{patch::make_patch_op(&read_tsc, &detail::read_tsc_lfence)};
    (void)patch::StaticCallPatcher::patch(ops);
  }
}

bool fsgsbase_enabled() noexcept { return g_fsgsbase; }
}  // namespace kernel::hw
