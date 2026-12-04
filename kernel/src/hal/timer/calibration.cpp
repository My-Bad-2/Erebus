// For a better explanation, visit: https://osdev.wiki/wiki/TSC

#include "hal/timer/calibration.hpp"

#include <limits>

#include "hal/hal.hpp"
#include "hal/io.hpp"
#include "hal/msr.hpp"

namespace kernel::hw::timer {
namespace {
[[nodiscard]] Result probe_hypervisor(const CpuInfo& cpu) noexcept {
  if (!cpu.is_virtualized()) {
    return {};
  }

  auto [max_hv, _, _, _] = cpu.query(0x40000000);
  if (max_hv < 0x40000010 || max_hv >= 0x40010000) {
    return {};
  }

  auto [tsc_khz, apic_khz, _, _] = cpu.query(0x40000010);

  Result res{};
  if (tsc_khz >= 100'000 && tsc_khz <= 20'000'000) {
    res.source = Source::HypervisorLeaf;
    res.tsc_hz = static_cast<std::uint64_t>(tsc_khz) * 1'000ul;
  }

  if (apic_khz >= 1'000 && apic_khz <= 10'000'000) {
    res.apic_bus_hz = static_cast<std::uint64_t>(apic_khz) * 1'000ul;
  }

  return res;
}

[[nodiscard]] std::uint64_t lookup_intel_crystal_hz(const CpuInfo& cpu) noexcept {
  switch (cpu.microarchitecture()) {
    case UArch::Skylake:
    case UArch::KabyLake_CoffeeLake:
      return 24'000'000ul;  // 24 MHz (6th-9th Gen Core Client)
    case UArch::CascadeLake:
      return 25'000'000ul;  // 25 MHz (Skylake-X / Cascade Lake Xeon)
    case UArch::Goldmont:
      // Gemini Lake (0x7A) = 25 MHz, Apollo Lake (0x5C) = 19.2 MHz
      return (cpu.model() == 0x7A) ? 25'000'000ul : 19'200'000ul;
    default:
      return 0;
  }
}

[[nodiscard]] Result probe_intel(const CpuInfo& cpu) noexcept {
  if (cpu.vendor() != Vendor::Intel) {
    return {};
  }

  Result res{};

  // CPUID 0x15 (Intel SDM Vol. 1, Table 21-53): TSC Hz = ECX * EBX / EAX, and the APIC timer
  // ticks at ECX, the crystal clock.
  if (cpu.max_leaf() >= 0x15) {
    auto [denom, numer, crystal_raw, _] = cpu.query(0x15);

    std::uint64_t crystal_hz = crystal_raw;
    // Workaround for Skylake/KabyLake/Goldmont where CPUID.15H:ECX is 0.
    if (crystal_hz == 0) {
      crystal_hz = lookup_intel_crystal_hz(cpu);
    }

    if (crystal_hz != 0 && denom != 0 && numer != 0) {
      res.tsc_hz =
          static_cast<std::uint64_t>((static_cast<__uint128_t>(crystal_hz) * numer) / denom);
      res.apic_bus_hz = crystal_hz;
      res.source = Source::IntelCpuid15;
      return res;
    }
  }

  // Intel CPUID Leaf 0x16 (Processor Frequency Information Leaf)
  // Source: Intel SDM Vol. 1 Table 21-54: EAX[15:0] = Base MHz, ECX[15:0] = Bus Reference MHz.
  if (cpu.base_mhz() >= 100 && cpu.base_mhz() <= 20'000) {
    res.tsc_hz = static_cast<std::uint64_t>(cpu.base_mhz()) * 1'000'000ul;
    res.source = Source::IntelCpuid16;
    return res;
  }

  // Pre-Skylake Intel via MSR_PLATFORM_INFO (0xCE): validate uarch before accessing the MSR.
  if (!cpu.is_virtualized()) {
    switch (cpu.microarchitecture()) {
      case UArch::Nehalem:
      case UArch::Westmere: {
        const std::uint64_t ratio =
            MsrPlatformInfo{read::msr(MSR_PLATFORM_INFO)}.get_max_non_turbo_ratio();
        if (ratio != 0) {
          // Intel SDM Vol 3B. 22.7.3.2 (BCLK = 133.333 MHz [400 MHz / 3]).
          res.tsc_hz = ratio * 400'000'000ul / 3ul;
          res.apic_bus_hz = 400'000'000ul / 3ul;
          res.source = Source::IntelMsrPlatformInfo;
          return res;
        }

        break;
      }
      case UArch::SandyBridge:
      case UArch::IvyBridge:
      case UArch::Haswell:
      case UArch::Broadwell: {
        const std::uint64_t ratio =
            MsrPlatformInfo{read::msr(MSR_PLATFORM_INFO)}.get_max_non_turbo_ratio();
        if (ratio != 0) {
          // Intel SDM Vol 3B. 22.7.3.1 (BCLK = 100 MHz).
          res.tsc_hz = ratio * 100'000'000ul;
          res.apic_bus_hz = 100'000'000ul;
          res.source = Source::IntelMsrPlatformInfo;
          return res;
        }

        break;
      }
      default:
        break;
    }
  }

  return res;
}

[[nodiscard]] std::uint32_t read_amd_num_boost_states(const CpuInfo& cpu) noexcept {
  if (!cpu.has<Feature::AMD_CPB>()) {
    return 0;
  }

  const AmdNbCfgMsr nb_cfg{read::msr(MSR_AMD_NB_CFG)};
  if (!nb_cfg.get_enable_cf8_ext_cfg()) {
    write::msr(MSR_AMD_NB_CFG, nb_cfg.with_enable_cf8_ext_cfg().raw());
  }

  // Bus 0, device 0x18 (node 0), function 4, extended offset 0x15C, as a CF8 address.
  constexpr std::uint32_t PCI_CF8 = (1u << 31) | (1u << 24) | (0x18u << 11) | (4u << 8) | 0x5Cu;
  constexpr PmioResource pci_cfg{0xCF8};
  pci_cfg.write<std::uint32_t>(0, PCI_CF8);

  // Read 0xCFC.
  const AmdCpbControlReg cpb_ctrl{pci_cfg.read<std::uint32_t>(4)};

  if (!nb_cfg.get_enable_cf8_ext_cfg()) {
    write::msr(MSR_AMD_NB_CFG, nb_cfg.raw());
  }

  if (cpb_ctrl.raw() == std::numeric_limits<std::uint32_t>::max()) {
    return 0;
  }

  const std::uint32_t raw_boost = cpb_ctrl.get_num_boost_states();
  return cpu.microarchitecture() == UArch::K10 ? (raw_boost & 0x1u) : (raw_boost & 0x7u);
}

[[nodiscard]] Result probe_amd(const CpuInfo& cpu) noexcept {
  // The P-state MSRs describe the real silicon; a hypervisor's TSC need not run at P0.
  if (cpu.vendor() != Vendor::Amd || cpu.is_virtualized() || !cpu.has<Feature::AMD_HWPSTATE>()) {
    return {};
  }

  Result res{};
  switch (cpu.microarchitecture()) {
    case UArch::Zen1:
    case UArch::Zen2:
    case UArch::Zen3:
    case UArch::Zen4: {
      // P0 COF (Hz) = (CpuFid[7:0] * 200 MHz) / CpuDfsId[13:8]
      const MsrZenPStateP0 p0{read::msr(MSR_AMD_PSTATE_DEF_BASE)};
      const std::uint64_t fid = p0.get_cpu_fid();
      const std::uint64_t dfs_id = p0.get_cpu_dfs_id();

      if (p0.get_pstate_en() && fid >= 0x10 && dfs_id >= 0x08) {
        res.tsc_hz = fid * 200'000'000ul / dfs_id;
        res.source = Source::AmdMsrPstateDef;
      }

      return res;
    }
    case UArch::Zen5: {
      // P0 COF (Hz) = CpuFid[11:0] * 5 MHz (where 5 MHz = 100 MHz REFCLK / 20)
      const MsrZen5PStateP0 p0{read::msr(MSR_AMD_PSTATE_DEF_BASE)};
      const std::uint64_t fid = p0.get_cpu_fid();

      if (p0.get_pstate_en() && fid >= 0x10) {
        res.tsc_hz = fid * 5'000'000ul;
        res.source = Source::AmdMsrPstateDef;
      }

      return res;
    }
    case UArch::K10:
    case UArch::BulldozerFamily:
    case UArch::Jaguar_Puma: {
      // Software P0 = MSRC0010064 + D18F4x15C[NumBoostStates]
      // CoreCOF = (100 MHz * (CpuFid[5:0] + 10h)) >> CpuDid[8:6]
      const std::uint32_t boost_states = read_amd_num_boost_states(cpu);
      if (boost_states < 8) {
        const MsrLegacyPStateP0 p0{read::msr(MSR_AMD_PSTATE_DEF_BASE + boost_states)};
        const std::uint64_t fid = p0.get_cpu_fid();
        const std::uint64_t did = p0.get_cpu_did();

        if (p0.get_pstate_en() && did <= 4) {
          res.tsc_hz = (100'000'000ul * (fid + 0x10)) >> did;
          res.source = Source::AmdMsrPstateDef;
        }
      }

      return res;
    }
    default:
      return res;
  }
}
}  // namespace

bool is_tsc_invariant(const CpuInfo& cpu) noexcept {
  if (cpu.has<hw::Feature::INVARIANT_TSC>()) {
    return true;
  }

  // Invariant TSC is masked by default for live-migration compatibility unless +invtsc is passed,
  // but both KVM and TCG back guest TSC with a monotonic clock.
  if (cpu.hypervisor() == Hypervisor::Kvm || cpu.hypervisor() == Hypervisor::Qemu) {
    return true;
  }

  // Any known hypervisor advertising the standard 0x40000010 timing leaf provides a fixed-frequency
  // virtual TSC.
  if (cpu.is_virtualized() && cpu.hypervisor() != Hypervisor::None &&
      cpu.hypervisor() != Hypervisor::Unknown) {
    auto [max_hv, _, _, _] = cpu.query(0x40000000);
    if (max_hv >= 0x40000010 && max_hv < 0x40010000) {
      auto [tsc_khz, _, _, _] = cpu.query(0x40000010);
      return tsc_khz != 0;
    }
  }

  return false;
}

Result probe_hardware_frequencies(const CpuInfo& cpu) noexcept {
  const Result hv = probe_hypervisor(cpu);
  if (hv.tsc_hz != 0) {
    return hv;
  }

  Result vendor_res{};
  if (cpu.vendor() == Vendor::Intel) {
    vendor_res = probe_intel(cpu);
  } else if (cpu.vendor() == Vendor::Amd) {
    vendor_res = probe_amd(cpu);
  }

  if (vendor_res.apic_bus_hz == 0) {
    vendor_res.apic_bus_hz = hv.apic_bus_hz;
  }

  return vendor_res;
}
}  // namespace kernel::hw::timer