#include "pci/power.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <time/chrono.hpp>

#include "sys/syscalls.hpp"

namespace user::pci {
namespace {
using namespace ulib::literals;
constexpr std::uint64_t ONE_MS = (1_ms).to_ns();

constexpr std::uint16_t PMCSR_OFFSET = 4;
constexpr std::uint16_t PMCSR_STATE_MASK = 0x0003u;
constexpr std::uint16_t PMCSR_NO_SOFT_RESET = 1u << 3;
constexpr std::uint16_t PMCSR_PME_STATUS = 1u << 15;

constexpr std::uint16_t STATUS_ERROR_BITS = 0xF900u;

constexpr std::uint16_t PCIE_DEVCTL_OFFSET = 8;
constexpr std::uint16_t PCIE_DEVCTL_INITIATE_FLR = 1u << 15;
constexpr std::uint16_t PCIE_DEVSTS_OFFSET = 10;
constexpr std::uint16_t PCIE_DEVSTS_ERROR_BITS = 0x000Fu;
constexpr std::uint16_t PCIE_DEVSTS_TRANSACTIONS_PENDING = 1u << 5;
constexpr std::uint16_t PCIE_LNKCAP_OFFSET = 12;
constexpr std::uint32_t PCIE_LNKCAP_DLL_ACTIVE_REP = 1u << 20;
constexpr std::uint16_t PCIE_LNKSTS_OFFSET = 18;
constexpr std::uint16_t PCIE_LNKSTS_DLL_ACTIVE = 1u << 13;
constexpr std::uint16_t PCIE_SLTCAP_OFFSET = 20;
constexpr std::uint32_t PCIE_SLTCAP_HOTPLUG_CAP = 1u << 6;
constexpr std::uint16_t PCIE_DEVCTL2_OFFSET = 40;

constexpr std::uint16_t AER_UNCORR_STATUS_OFFSET = 0x04;
constexpr std::uint16_t AER_UNCORR_MASK_OFFSET = 0x08;
constexpr std::uint16_t AER_UNCORR_SEV_OFFSET = 0x0C;
constexpr std::uint16_t AER_CORR_STATUS_OFFSET = 0x10;
constexpr std::uint16_t AER_CORR_MASK_OFFSET = 0x14;

constexpr std::uint16_t PCI_EXP_ROM_BAR_TYPE0 = 0x30;
constexpr std::uint16_t PCI_EXP_ROM_BAR_TYPE1 = 0x38;

constexpr std::uint16_t BRIDGE_CTRL_REG = 0x3E;
constexpr std::uint16_t BRIDGE_CTRL_SBR = 1u << 6;

constexpr std::uint16_t PCIE_DEVCTL_RELAXED_ORDER = 1u << 4;
constexpr std::uint16_t PCIE_DEVCTL_MPS_SHIFT = 5;
constexpr std::uint16_t PCIE_DEVCTL_MPS_MASK = 0x7u << PCIE_DEVCTL_MPS_SHIFT;
constexpr std::uint16_t PCIE_DEVCTL_MRRS_SHIFT = 12;
constexpr std::uint16_t PCIE_DEVCTL_MRRS_MASK = 0x7u << PCIE_DEVCTL_MRRS_SHIFT;

[[nodiscard]] constexpr std::uint8_t encode_payload_size(std::uint16_t bytes) noexcept {
  switch (bytes) {
    case 128:
      return 0;
    case 256:
      return 1;
    case 512:
      return 2;
    case 1024:
      return 3;
    case 2048:
      return 4;
    case 4096:
      return 5;
    default:
      return 0xFF;
  }
}

[[nodiscard]] bool bridge_has_carved_descendants(const EcamSpace& ecam,
                                                 const DeviceDescriptor& bridge) noexcept {
  for (std::uint16_t bus = bridge.secondary_bus; bus <= bridge.subordinate_bus; ++bus) {
    const auto b = static_cast<std::uint8_t>(bus);
    for (std::uint8_t dev = 0; dev < 32; ++dev) {
      if (!ecam.has_function(Bdf{bridge.bdf.segment, b, dev, 0})) {
        return true;
      }

      const auto hdr =
          ecam.read<std::uint8_t>(Bdf{bridge.bdf.segment, b, dev, 0}, reg::HEADER_TYPE);
      if (hdr && is_multifunction(*hdr)) {
        for (std::uint8_t fn = 1; fn < 8; ++fn) {
          if (!ecam.has_function(Bdf{bridge.bdf.segment, b, dev, fn})) {
            return true;
          }
        }
      }
    }
  }

  return false;
}

[[nodiscard]] bool is_sole_child_of_bridge(const EcamSpace& ecam, const Topology& topo,
                                           const DeviceDescriptor& bridge, Bdf target) noexcept {
  for (const DeviceDescriptor& d : topo.devices()) {
    if (d.bdf.segment == bridge.bdf.segment && d.bdf != target && d.bdf != bridge.bdf &&
        d.bdf.bus >= bridge.secondary_bus && d.bdf.bus <= bridge.subordinate_bus) {
      return false;
    }
  }

  // Also ensure no kernel-carved or unenumerated hardware sits behind the same bridge.
  for (std::uint16_t bus = bridge.secondary_bus; bus <= bridge.subordinate_bus; ++bus) {
    const auto b = static_cast<std::uint8_t>(bus);
    for (std::uint8_t dev = 0; dev < 32; ++dev) {
      for (std::uint8_t fn = 0; fn < 8; ++fn) {
        const Bdf probe{bridge.bdf.segment, b, dev, fn};
        if (probe == target) {
          continue;
        }

        if (!ecam.has_function(probe)) {
          return false;
        }

        if (fn == 0) {
          const auto vid = ecam.read<std::uint16_t>(probe, reg::VENDOR_ID);
          if (!vid || *vid == INVALID_VENDOR_ID || *vid == 0) {
            break;
          }

          return false;
        }

        const auto vid = ecam.read<std::uint16_t>(probe, reg::VENDOR_ID);
        if (vid && *vid != INVALID_VENDOR_ID && *vid != 0) {
          return false;
        }
      }
    }
  }

  return true;
}

struct SavedConfigState {
  std::size_t bar_count{0};
  std::array<std::uint32_t, 6> bars{};
  std::uint32_t rom_bar{0};
  std::uint16_t command{0};
  std::uint8_t cache_line{0};
  std::uint8_t irq_line{0};
  bool has_devctl{false};
  std::uint16_t devctl{0};
  bool has_devctl2{false};
  std::uint16_t devctl2{0};
  bool has_aer{false};
  std::uint32_t aer_uncorr_mask{0};
  std::uint32_t aer_uncorr_sev{0};
  std::uint32_t aer_corr_mask{0};
};

[[nodiscard]] SavedConfigState save_config_state(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                                                 const DeviceCapabilities& caps) noexcept {
  SavedConfigState s{};
  s.bar_count = (kind == HeaderKind::Endpoint) ? 6 : 2;
  for (std::size_t i = 0; i < s.bar_count; ++i) {
    const std::uint16_t reg_off = reg::BAR0 + i * sizeof(std::uint32_t);
    s.bars[i] = ecam.read<std::uint32_t>(bdf, reg_off).value_or(0);
  }

  const std::uint16_t rom_reg =
      (kind == HeaderKind::Endpoint) ? PCI_EXP_ROM_BAR_TYPE0 : PCI_EXP_ROM_BAR_TYPE1;
  s.rom_bar = ecam.read<std::uint32_t>(bdf, rom_reg).value_or(0);
  s.command = ecam.read<std::uint16_t>(bdf, reg::COMMAND).value_or(0);
  s.cache_line = ecam.read<std::uint8_t>(bdf, reg::CACHE_LINE_SIZE).value_or(0);
  s.irq_line = ecam.read<std::uint8_t>(bdf, reg::INTERRUPT_LINE).value_or(0);

  if (caps.pcie.present()) {
    s.has_devctl = true;
    s.devctl = ecam.read<std::uint16_t>(bdf, caps.pcie.offset + PCIE_DEVCTL_OFFSET).value_or(0);
    if (caps.pcie.version >= 2 && caps.pcie.offset + PCIE_DEVCTL2_OFFSET + 2u <= 0x100u) {
      s.has_devctl2 = true;
      s.devctl2 = ecam.read<std::uint16_t>(bdf, caps.pcie.offset + PCIE_DEVCTL2_OFFSET).value_or(0);
    }
  }

  if (caps.aer.present()) {
    s.has_aer = true;
    s.aer_uncorr_mask =
        ecam.read<std::uint32_t>(bdf, caps.aer.offset + AER_UNCORR_MASK_OFFSET).value_or(0);
    s.aer_uncorr_sev =
        ecam.read<std::uint32_t>(bdf, caps.aer.offset + AER_UNCORR_SEV_OFFSET).value_or(0);
    s.aer_corr_mask =
        ecam.read<std::uint32_t>(bdf, caps.aer.offset + AER_CORR_MASK_OFFSET).value_or(0);
  }

  return s;
}

void restore_config_state(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                          const DeviceCapabilities& caps, const SavedConfigState& s) noexcept {
  for (std::size_t i = 0; i < s.bar_count; ++i) {
    const std::uint16_t reg_off = reg::BAR0 + i * sizeof(std::uint32_t);
    (void)ecam.write<std::uint32_t>(bdf, reg_off, s.bars[i]);
  }

  const std::uint16_t rom_reg =
      (kind == HeaderKind::Endpoint) ? PCI_EXP_ROM_BAR_TYPE0 : PCI_EXP_ROM_BAR_TYPE1;
  (void)ecam.write<std::uint32_t>(bdf, rom_reg, s.rom_bar);
  (void)ecam.write<std::uint8_t>(bdf, reg::CACHE_LINE_SIZE, s.cache_line);
  (void)ecam.write<std::uint8_t>(bdf, reg::INTERRUPT_LINE, s.irq_line);

  if (s.has_devctl && caps.pcie.present()) {
    (void)ecam.write<std::uint16_t>(
        bdf, caps.pcie.offset + PCIE_DEVCTL_OFFSET,
        static_cast<std::uint16_t>(s.devctl & ~PCIE_DEVCTL_INITIATE_FLR));
  }

  if (s.has_devctl2 && caps.pcie.present()) {
    (void)ecam.write<std::uint16_t>(bdf, caps.pcie.offset + PCIE_DEVCTL2_OFFSET, s.devctl2);
  }

  if (s.has_aer && caps.aer.present()) {
    (void)ecam.write<std::uint32_t>(bdf, caps.aer.offset + AER_UNCORR_MASK_OFFSET,
                                    s.aer_uncorr_mask);
    (void)ecam.write<std::uint32_t>(bdf, caps.aer.offset + AER_UNCORR_SEV_OFFSET, s.aer_uncorr_sev);
    (void)ecam.write<std::uint32_t>(bdf, caps.aer.offset + AER_CORR_MASK_OFFSET, s.aer_corr_mask);
  }

  (void)ecam.write<std::uint16_t>(bdf, reg::COMMAND,
                                  CommandReg{s.command}.without_bus_master().raw());

  // Clear RW1C error status bits left over from reset / power-state transitions.
  (void)ecam.write<std::uint16_t>(bdf, reg::STATUS, STATUS_ERROR_BITS);
  if (caps.pcie.present()) {
    (void)ecam.write<std::uint16_t>(bdf, caps.pcie.offset + PCIE_DEVSTS_OFFSET,
                                    PCIE_DEVSTS_ERROR_BITS);
  }

  clear_aer_errors(ecam, bdf, caps);
}

void drain_pending_transactions(const EcamSpace& ecam, Bdf bdf,
                                const DeviceCapabilities& caps) noexcept {
  if (!caps.pcie.present()) {
    return;
  }

  const std::uint16_t devsts_reg = caps.pcie.offset + PCIE_DEVSTS_OFFSET;
  for (int i = 0; i < 100; ++i) {
    const auto sts = ecam.read<std::uint16_t>(bdf, devsts_reg).value_or(0);
    if ((sts & PCIE_DEVSTS_TRANSACTIONS_PENDING) == 0) {
      break;
    }

    (void)sys::time::sleep_for(ONE_MS);
  }
}

[[nodiscard]] bool wait_crs_ready(const EcamSpace& ecam, Bdf bdf) noexcept {
  for (int i = 0; i < 100; ++i) {
    const auto vid = ecam.read<std::uint16_t>(bdf, reg::VENDOR_ID);
    if (vid && *vid != INVALID_VENDOR_ID && *vid != 0x0001 && *vid != 0x0000) {
      return true;
    }

    (void)sys::time::sleep_for(ONE_MS);
  }

  return false;
}

[[nodiscard]] bool is_legal_pm_transition(PowerState cur, PowerState target) noexcept {
  if (cur == target) {
    return true;
  }

  // PCI Power Management Spec Table 5-2 allowed transitions.
  switch (cur) {
    case PowerState::D0:
      return true;
    case PowerState::D1:
      return target == PowerState::D0 || target == PowerState::D2 || target == PowerState::D3Hot;
    case PowerState::D2:
      return target == PowerState::D0 || target == PowerState::D3Hot;
    case PowerState::D3Hot:
      return target == PowerState::D0;
  }

  return false;
}
}  // namespace

sys::Result<PowerState> get_power_state(const EcamSpace& ecam, Bdf bdf,
                                        const DeviceCapabilities& caps) noexcept {
  if (!caps.pm.present()) [[unlikely]] {
    return PowerState::D0;
  }

  auto pmcsr = ecam.read<std::uint16_t>(bdf, caps.pm.offset + PMCSR_OFFSET);
  if (!pmcsr) [[unlikely]] {
    return std::unexpected(pmcsr.error());
  }

  return static_cast<PowerState>(*pmcsr & PMCSR_STATE_MASK);
}

sys::Result<void> set_power_state(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps,
                                  PowerState target) noexcept {
  if (!caps.pm.present()) [[unlikely]] {
    if (target == PowerState::D0) {
      return {};
    }

    return std::unexpected(sys::Error::NotImplemented);
  }

  if ((target == PowerState::D1 && !caps.pm.d1_supported) ||
      (target == PowerState::D2 && !caps.pm.d2_supported)) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  const std::uint16_t pmcsr_reg = caps.pm.offset + PMCSR_OFFSET;
  const auto cur_raw = ecam.read<std::uint16_t>(bdf, pmcsr_reg);
  if (!cur_raw) [[unlikely]] {
    return std::unexpected(cur_raw.error());
  }

  const auto cur_state = static_cast<PowerState>(*cur_raw & PMCSR_STATE_MASK);
  if (cur_state == target) {
    return {};
  }

  if (!is_legal_pm_transition(cur_state, target)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  // If leaving D3hot without No_Soft_Reset, hardware resets device config to defaults on D0 entry.
  const bool d3_resets_config = (cur_state == PowerState::D3Hot && target == PowerState::D0 &&
                                 (*cur_raw & PMCSR_NO_SOFT_RESET) == 0);
  SavedConfigState saved{};
  auto kind = HeaderKind::Endpoint;
  if (d3_resets_config) {
    kind = header_kind(ecam.read<std::uint8_t>(bdf, reg::HEADER_TYPE).value_or(0));
    saved = save_config_state(ecam, bdf, kind, caps);
  }

  // Preserve PME_STATUS (RW1C) by clearing bit 15 when writing, and set the new state.
  const auto next = static_cast<std::uint16_t>((*cur_raw & ~(PMCSR_STATE_MASK | PMCSR_PME_STATUS)) |
                                               std::to_underlying(target));

  const auto res = ecam.write<std::uint16_t>(bdf, pmcsr_reg, next);
  if (!res) [[unlikely]] {
    return res;
  }

  // PCI PM Spec Table 5-6: 10ms recovery for D3hot <-> D0 transitions.
  if (cur_state == PowerState::D3Hot || target == PowerState::D3Hot) {
    (void)sys::time::sleep_for(10 * ONE_MS);
  } else {
    (void)sys::time::sleep_for(ONE_MS);
  }

  if (d3_resets_config) {
    if (!wait_crs_ready(ecam, bdf)) [[unlikely]] {
      return std::unexpected(sys::Error::Timeout);
    }

    restore_config_state(ecam, bdf, kind, caps, saved);
  }

  return {};
}

sys::Result<void> reset_flr(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                            const DeviceCapabilities& caps) noexcept {
  if (!caps.pcie.present() || !caps.pcie.flr_capable) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  const SavedConfigState saved = save_config_state(ecam, bdf, kind, caps);

  // Quiesce DMA and interrupts.
  const auto quiet = CommandReg{saved.command}.without_bus_master().with_interrupt_disable();
  const auto res = ecam.write<std::uint16_t>(bdf, reg::COMMAND, quiet.raw());
  if (!res) [[unlikely]] {
    return res;
  }

  drain_pending_transactions(ecam, bdf, caps);

  // Trigger FLR and wait the PCIe-mandated 100 ms recovery period.
  const std::uint16_t devctl_reg = caps.pcie.offset + PCIE_DEVCTL_OFFSET;
  const auto result = ecam.modify<std::uint16_t>(bdf, devctl_reg, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v | PCIE_DEVCTL_INITIATE_FLR);
  });

  if (!result) [[unlikely]] {
    return result;
  }

  (void)sys::time::sleep_for(100 * ONE_MS);

  if (!wait_crs_ready(ecam, bdf)) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  restore_config_state(ecam, bdf, kind, caps, saved);
  return {};
}

void clear_aer_errors(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps) noexcept {
  if (!caps.aer.present()) [[unlikely]] {
    return;
  }

  (void)ecam.write<std::uint32_t>(bdf, caps.aer.offset + AER_UNCORR_STATUS_OFFSET, 0xFFFFFFFF);
  (void)ecam.write<std::uint32_t>(bdf, caps.aer.offset + AER_CORR_STATUS_OFFSET, 0xFFFFFFFF);
}

namespace {
[[nodiscard]] sys::Result<void> reset_pm_d3hot(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                                               const DeviceCapabilities& caps) noexcept {
  if (!caps.pm.present()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  const std::uint16_t pmcsr_reg = caps.pm.offset + PMCSR_OFFSET;
  const auto cur_raw = ecam.read<std::uint16_t>(bdf, pmcsr_reg);
  if (!cur_raw) [[unlikely]] {
    return std::unexpected(cur_raw.error());
  }

  if ((*cur_raw & PMCSR_NO_SOFT_RESET) != 0) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  const SavedConfigState saved = save_config_state(ecam, bdf, kind, caps);
  const auto quiet = CommandReg{saved.command}.without_bus_master().with_interrupt_disable();
  if (const auto res = ecam.write<std::uint16_t>(bdf, reg::COMMAND, quiet.raw()); !res)
      [[unlikely]] {
    return res;
  }

  drain_pending_transactions(ecam, bdf, caps);

  const auto write_state = [&](PowerState state) noexcept {
    const auto val = static_cast<std::uint16_t>(
        (*cur_raw & ~(PMCSR_STATE_MASK | PMCSR_PME_STATUS)) | std::to_underlying(state));
    return ecam.write<std::uint16_t>(bdf, pmcsr_reg, val);
  };

  if (const auto res = write_state(PowerState::D3Hot); !res) [[unlikely]] {
    return res;
  }

  (void)sys::time::sleep_for(10 * ONE_MS);

  if (const auto res = write_state(PowerState::D0); !res) [[unlikely]] {
    return res;
  }

  (void)sys::time::sleep_for(10 * ONE_MS);

  if (!wait_crs_ready(ecam, bdf)) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  restore_config_state(ecam, bdf, kind, caps, saved);
  return {};
}
}  // namespace

sys::Result<void> reset_device(const EcamSpace& ecam, const Topology& topo,
                               const DeviceDescriptor& dev) noexcept {
  if (dev.caps.pcie.present() && dev.caps.pcie.flr_capable) {
    return reset_flr(ecam, dev.bdf, dev.kind(), dev.caps);
  }

  // Fallback 1: Secondary Bus Reset on parent Type 1 bridge if `dev` is its sole descendant.
  const DeviceDescriptor* bridge = dev.has_parent_bridge ? topo.find(dev.parent_bridge) : nullptr;
  const bool is_pci_bridge = bridge != nullptr && bridge->kind() == HeaderKind::PciBridge;
  if (!is_pci_bridge || !is_sole_child_of_bridge(ecam, topo, *bridge, dev.bdf)) [[unlikely]] {
    // Fallback 2: PCI PM D3hot -> D0 soft reset when No_Soft_Reset == 0.
    const auto pm_res = reset_pm_d3hot(ecam, dev.bdf, dev.kind(), dev.caps);
    if (pm_res || pm_res.error() != sys::Error::NotImplemented) {
      return pm_res;
    }

    return std::unexpected(is_pci_bridge ? sys::Error::InvalidState : sys::Error::NotImplemented);
  }

  const SavedConfigState saved = save_config_state(ecam, dev.bdf, dev.kind(), dev.caps);

  (void)ecam.write<std::uint16_t>(
      dev.bdf, reg::COMMAND,
      CommandReg{saved.command}.without_bus_master().with_interrupt_disable().raw());

  drain_pending_transactions(ecam, dev.bdf, dev.caps);

  // Assert SBR for 2 ms, deassert, wait 100 ms (Trhfa) + DLL Link Active if supported.
  auto res = ecam.modify<std::uint16_t>(bridge->bdf, BRIDGE_CTRL_REG, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v | BRIDGE_CTRL_SBR);
  });

  if (!res) [[unlikely]] {
    return res;
  }

  (void)sys::time::sleep_for(2 * ONE_MS);

  res = ecam.modify<std::uint16_t>(bridge->bdf, BRIDGE_CTRL_REG, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v & ~BRIDGE_CTRL_SBR);
  });

  if (!res) [[unlikely]] {
    return res;
  }

  (void)sys::time::sleep_for(100 * ONE_MS);

  if (bridge->caps.pcie.present()) {
    const auto lnkcap =
        ecam.read<std::uint32_t>(bridge->bdf, bridge->caps.pcie.offset + PCIE_LNKCAP_OFFSET)
            .value_or(0);

    if ((lnkcap & PCIE_LNKCAP_DLL_ACTIVE_REP) != 0) {
      const std::uint16_t lnksts_reg = bridge->caps.pcie.offset + PCIE_LNKSTS_OFFSET;
      for (int i = 0; i < 1000; ++i) {
        const auto lnksts = ecam.read<std::uint16_t>(bridge->bdf, lnksts_reg).value_or(0);
        if ((lnksts & PCIE_LNKSTS_DLL_ACTIVE) != 0) {
          break;
        }

        (void)sys::time::sleep_for(ONE_MS);
      }
    }
  }

  if (!wait_crs_ready(ecam, dev.bdf)) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  restore_config_state(ecam, dev.bdf, dev.kind(), dev.caps, saved);
  // SBR can log surprise-down / link errors on the upstream bridge; clear them cleanly.
  (void)ecam.write<std::uint16_t>(bridge->bdf, reg::STATUS, STATUS_ERROR_BITS);
  if (bridge->caps.pcie.present()) {
    (void)ecam.write<std::uint16_t>(bridge->bdf, bridge->caps.pcie.offset + PCIE_DEVSTS_OFFSET,
                                    PCIE_DEVSTS_ERROR_BITS);
  }

  clear_aer_errors(ecam, bridge->bdf, bridge->caps);
  return {};
}

void tune_pcie_tree(const EcamSpace& ecam, const Topology& topo) noexcept {
  const auto is_descendant_of = [&](const DeviceDescriptor& candidate,
                                    Bdf root_bdf) noexcept -> bool {
    const DeviceDescriptor* cur = &candidate;
    for (int depth = 0; depth < 32; ++depth) {
      if (cur->bdf == root_bdf) {
        return true;
      }

      if (!cur->has_parent_bridge) {
        return false;
      }

      cur = topo.find(cur->parent_bridge);
      if (cur == nullptr) {
        return false;
      }
    }

    return false;
  };

  for (const DeviceDescriptor& root : topo.devices()) {
    if (!root.caps.pcie.present()) {
      continue;
    }

    const DeviceDescriptor* parent =
        root.has_parent_bridge ? topo.find(root.parent_bridge) : nullptr;
    if (parent != nullptr && parent->caps.pcie.present()) {
      continue;
    }

    // Compute the minimum MaxPayloadSize across the entire subtree rooted at `root`.
    // Never allow an upstream bridge to advertise a larger MPS than any downstream endpoint.
    std::uint16_t subtree_mps = root.caps.pcie.max_payload_bytes;
    for (const DeviceDescriptor& d : topo.devices()) {
      if (!is_descendant_of(d, root.bdf)) {
        continue;
      }

      if (d.caps.pcie.present() && d.caps.pcie.max_payload_bytes < subtree_mps) {
        subtree_mps = d.caps.pcie.max_payload_bytes;
      }

      if (d.kind() == HeaderKind::PciBridge) {
        if (d.caps.pcie.present()) {
          const auto sltcap =
              ecam.read<std::uint32_t>(d.bdf, d.caps.pcie.offset + PCIE_SLTCAP_OFFSET).value_or(0);
          if ((sltcap & PCIE_SLTCAP_HOTPLUG_CAP) != 0) {
            subtree_mps = 128;
          }
        }

        if (bridge_has_carved_descendants(ecam, d)) {
          subtree_mps = 128;
        }
      }
    }

    const std::uint8_t mps_code = encode_payload_size(subtree_mps);
    if (mps_code == 0xFF) {
      continue;
    }

    for (const DeviceDescriptor& d : topo.devices()) {
      if (!d.caps.pcie.present() || !is_descendant_of(d, root.bdf)) {
        continue;
      }

      const std::uint16_t devctl = d.caps.pcie.offset + PCIE_DEVCTL_OFFSET;
      (void)ecam.modify<std::uint16_t>(d.bdf, devctl, [mps_code](std::uint16_t v) {
        std::uint16_t val = (v & ~PCIE_DEVCTL_MPS_MASK);
        val |= std::uint16_t{mps_code} << PCIE_DEVCTL_MPS_SHIFT;
        val |= PCIE_DEVCTL_RELAXED_ORDER;
        return val;
      });
    }
  }
}

sys::Result<void> set_mrrs(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps,
                           std::uint16_t bytes) noexcept {
  if (!caps.pcie.present()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  const std::uint8_t code = encode_payload_size(bytes);
  if (code == 0xFF) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const std::uint16_t devctl = caps.pcie.offset + PCIE_DEVCTL_OFFSET;
  return ecam.modify<std::uint16_t>(bdf, devctl, [code](std::uint16_t v) {
    std::uint16_t val = v & ~PCIE_DEVCTL_MRRS_MASK;
    val |= std::uint16_t{code} << PCIE_DEVCTL_MRRS_SHIFT;
    return val;
  });
}
}  // namespace user::pci