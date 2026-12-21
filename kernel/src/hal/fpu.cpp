module;

#include <macros/assert.hpp>
#include <macros/static_call.hpp>

module erebus.kernel;

import erebus.base;
import :base;
import std;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :pagemap_detail;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::hw::fpu {
namespace {
constexpr std::uint64_t XCOMP_BV_COMPACTED = 1ul << 63;

struct AreaLayout {
  std::uint64_t mask;
  std::size_t size;
};

AreaLayout g_plain{.mask = 0, .size = XSAVE_HEADER_OFFSET};
AreaLayout g_amx{.mask = 0, .size = 0};
bool g_compacted = false;

[[nodiscard]] constexpr std::uint32_t low_half(std::uint64_t mask) noexcept {
  return static_cast<std::uint32_t>(mask);
}

[[nodiscard]] constexpr std::uint32_t high_half(std::uint64_t mask) noexcept {
  return static_cast<std::uint32_t>(mask >> 32);
}

[[nodiscard]] std::size_t measure_area(std::uint64_t mask, bool compacted) noexcept {
  constexpr std::uint32_t ALIGN_TO_64 = 1u << 1;
  std::size_t size = XSAVE_HEADER_OFFSET + sizeof(XSaveHeader);

  // x87 and SSE, components 0 and 1, live in the legacy region.
  for (std::uint32_t component = 2; component < 64; ++component) {
    if (((mask >> component) & 1ul) == 0) {
      continue;
    }

    auto info = CpuInfo::query(0xD, component);
    if (!compacted) {
      size = std::max<std::size_t>(size, static_cast<std::size_t>(info.ebx) + info.eax);
      continue;
    }

    if ((info.ecx & ALIGN_TO_64) != 0) {
      size = klib::maths::align_up(size, AREA_ALIGNMENT);
    }

    size += info.eax;
  }

  return size;
}

// Whether IA32_XFD can keep tile data away from the threads that did not ask for it. Without that
// it would be enabled for everyone and saved for no one.
[[nodiscard]] bool can_fence_tile_data(const CpuInfo* cpu) noexcept {
  constexpr std::uint32_t TILE_DATA_COMPONENT = 18;
  constexpr std::uint32_t SUPPORTS_XFD = 1u << 2;

  return cpu->has<Feature::AMX_TILE>() && cpu->has<Feature::XFD>() &&
         (CpuInfo::query(0xD, TILE_DATA_COMPONENT).ecx & SUPPORTS_XFD) != 0;
}

[[nodiscard]] constexpr XCR0 build_xcr0(std::uint64_t supported, bool allow_amx) noexcept {
  constexpr std::uint64_t kBase = XCR0{}.with_x87().with_sse().raw();
  constexpr std::uint64_t kAvx = XCR0{}.with_avx().raw();
  constexpr std::uint64_t kAvx512 = XCR0{}.with_opmask().with_zmm_hi256().with_hi16_zmm().raw();
  constexpr std::uint64_t kAmx = XCR0{}.with_xtilecfg().with_xtiledata().raw();

  std::uint64_t enabled = kBase & supported;
  if ((enabled & kBase) == kBase && (supported & kAvx) == kAvx) {
    enabled |= kAvx;
    if ((supported & kAvx512) == kAvx512) {
      enabled |= kAvx512;
    }
  }

  if (allow_amx && (supported & kAmx) == kAmx) {
    enabled |= kAmx;
  }

  return XCR0{enabled};
}
}  // namespace

namespace {
void cpu_fxsave(void* buffer, std::uint64_t) noexcept {
  asm volatile("fxsave64 %0" : "=m"(*static_cast<std::uint8_t*>(buffer)) : : "memory");
}

void cpu_fxrestore(const void* buffer, std::uint64_t) noexcept {
  asm volatile("fxrstor64 %0" : : "m"(*static_cast<const std::uint8_t*>(buffer)) : "memory");
}

void cpu_xsave(void* buffer, std::uint64_t mask) noexcept {
  asm volatile("xsave64 %0"
               : "=m"(*static_cast<std::uint8_t*>(buffer))
               : "a"(low_half(mask)), "d"(high_half(mask))
               : "memory");
}

void cpu_xsaveopt(void* buffer, std::uint64_t mask) noexcept {
  asm volatile("xsaveopt64 %0"
               : "=m"(*static_cast<std::uint8_t*>(buffer))
               : "a"(low_half(mask)), "d"(high_half(mask))
               : "memory");
}

void cpu_xsavec(void* buffer, std::uint64_t mask) noexcept {
  asm volatile("xsavec64 %0"
               : "=m"(*static_cast<std::uint8_t*>(buffer))
               : "a"(low_half(mask)), "d"(high_half(mask))
               : "memory");
}

void cpu_xrstor(const void* buffer, std::uint64_t mask) noexcept {
  asm volatile("xrstor64 %0"
               :
               : "m"(*static_cast<const std::uint8_t*>(buffer)), "a"(low_half(mask)),
                 "d"(high_half(mask))
               : "memory");
}

void cpu_xsaves(void* buffer, std::uint64_t mask) noexcept {
  asm volatile("xsaves64 %0"
               : "=m"(*static_cast<std::uint8_t*>(buffer))
               : "a"(low_half(mask)), "d"(high_half(mask))
               : "memory");
}

void cpu_xrstors(const void* buffer, std::uint64_t mask) noexcept {
  asm volatile("xrstors64 %0"
               :
               : "m"(*static_cast<const std::uint8_t*>(buffer)), "a"(low_half(mask)),
                 "d"(high_half(mask))
               : "memory");
}
}  // namespace

DEFINE_STATIC_CALL(save, cpu_fxsave);
REGISTER_STATIC_CALL_ALT_PRIO(save, cpu_xsave, 100, Feature::XSAVE);
REGISTER_STATIC_CALL_ALT_PRIO(save, cpu_xsaveopt, 200, Feature::XSAVEOPT);
REGISTER_STATIC_CALL_ALT_PRIO(save, cpu_xsavec, 300, Feature::XSAVEC);

DEFINE_STATIC_CALL(saves, cpu_fxsave);
REGISTER_STATIC_CALL_ALT_PRIO(saves, cpu_xsave, 100, Feature::XSAVE);
REGISTER_STATIC_CALL_ALT_PRIO(saves, cpu_xsaveopt, 200, Feature::XSAVEOPT);
REGISTER_STATIC_CALL_ALT_PRIO(saves, cpu_xsavec, 300, Feature::XSAVEC);
REGISTER_STATIC_CALL_ALT_PRIO(saves, cpu_xsaves, 400, Feature::XSS, Feature::XSAVEC);

DEFINE_STATIC_CALL(restore, cpu_fxrestore);
REGISTER_STATIC_CALL_ALT_PRIO(restore, cpu_xrstor, 100, Feature::XSAVE);

DEFINE_STATIC_CALL(restores, cpu_fxrestore);
REGISTER_STATIC_CALL_ALT_PRIO(restores, cpu_xrstor, 100, Feature::XSAVE);
REGISTER_STATIC_CALL_ALT_PRIO(restores, cpu_xrstors, 200, Feature::XSS, Feature::XSAVEC);

void initialize() noexcept {
  const CpuInfo* cpu = percpu::self()->info;

  // We don't handle FPU lazily. Too risky.
  write::cr0(read::cr0().without_em().without_ts().with_mp().with_ne());

  CR4 cr4 = read::cr4().with_osfxsr().with_osxmmexcpt();
  cr4.set_osxsave(cpu->has<Feature::XSAVE>());
  write::cr4(cr4);

  // Mask all SIMD exceptions, set rounding to the nearest.
  constexpr std::uint32_t default_mxcsr = DEFAULT_MXCSR;
  asm volatile(
      "fninit\n\t"
      "ldmxcsr %0"
      :
      : "m"(default_mxcsr)
      : "memory");

  if (!cpu->has<Feature::XSAVE>()) {
    if (percpu::id() == 0) {
      utils::logger::info("FPU: no XSAVE, {}-byte save areas (FXSAVE)\n", g_plain.size);
    } else if (g_plain.mask != 0) [[unlikely]] {
      utils::logger::fatal("FPU: AP {} lacks XSAVE required by BSP\n", percpu::id());
    }

    return;
  }

  auto leaf0 = CpuInfo::query(0xD, 0);
  std::uint64_t supported_xcr0 = (static_cast<std::uint64_t>(leaf0.edx) << 32) | leaf0.eax;
  if ((supported_xcr0 & 3) != 3) [[unlikely]] {
    utils::logger::fatal("FPU: CPUID.0D:0 lacks mandatory x87/SSE support ({:#x})\n",
                         supported_xcr0);
  }

  XCR0 xcr0 = build_xcr0(supported_xcr0, can_fence_tile_data(cpu));
  write::xcr0(xcr0);

  if (xcr0.get_xtiledata()) {
    write::msr(MSR_IA32_XFD, XFD_NO_AMX.raw());
  }

  if (percpu::id() == 0) {
    g_compacted = cpu->has<Feature::XSAVEC>();

    std::uint64_t plain = xcr0.raw() & XCR0::STANDARD_MASK;
    g_plain = {.mask = plain, .size = measure_area(plain, g_compacted)};

    if (xcr0.get_xtiledata()) {
      std::uint64_t all = xcr0.raw() & XCR0::STANDARD_AMX_MASK;
      g_amx = {.mask = all, .size = measure_area(all, g_compacted)};
    }

    utils::logger::info("FPU: XCR0 {:#x}, {}-byte save areas ({})\n", xcr0.raw(), g_plain.size,
                        g_compacted ? "compacted" : "standard");
  } else {
    if ((xcr0.raw() & g_plain.mask) != g_plain.mask || (xcr0.raw() & g_amx.mask) != g_amx.mask ||
        cpu->has<Feature::XSAVEC>() != g_compacted) [[unlikely]] {
      utils::logger::fatal("FPU: AP {} XSAVE capabilities diverge from BSP\n", percpu::id());
    }
    if (measure_area(g_plain.mask, g_compacted) > g_plain.size ||
        (amx_available() && measure_area(g_amx.mask, g_compacted) > g_amx.size)) [[unlikely]] {
      utils::logger::fatal("FPU: AP {} XSAVE save area exceeds BSP layout\n", percpu::id());
    }
  }

  if (!cpu->has<Feature::XSS>()) {
    return;
  }

  // Keep IA32_XSS clear until save/restore buffers explicitly size supervisor states.
  write::msr(MSR_IA32_XSS, 0);
}

std::uint64_t state_mask(bool amx) noexcept {
  return amx && amx_available() ? g_amx.mask : g_plain.mask;
}

std::size_t area_size(bool amx) noexcept {
  return amx && amx_available() ? g_amx.size : g_plain.size;
}

bool amx_available() noexcept { return g_amx.mask != 0; }

void init_area(void* area, std::uint64_t mask) noexcept {
  KASSERT(area != nullptr &&
          klib::maths::is_aligned(reinterpret_cast<std::uintptr_t>(area), AREA_ALIGNMENT));
  std::construct_at(static_cast<LegacyArea*>(area));
  set_area_mask(area, mask);
}

void set_area_mask(void* area, std::uint64_t mask) noexcept {
  KASSERT(area != nullptr &&
          klib::maths::is_aligned(reinterpret_cast<std::uintptr_t>(area), AREA_ALIGNMENT));

  // FXSAVE has no header, and an XSTATE_BV of zero already means "all in the initial state".
  if (g_plain.mask == 0) {
    return;
  }

  auto header = reinterpret_cast<XSaveHeader*>(static_cast<std::byte*>(area) + XSAVE_HEADER_OFFSET);
  KASSERT((header->xstate_bv & ~mask) == 0);
  header->xcomp_bv = g_compacted ? (XCOMP_BV_COMPACTED | mask) : 0;
}
}  // namespace kernel::hw::fpu