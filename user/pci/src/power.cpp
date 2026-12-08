#include "power.hpp"

#include <array>
#include <chrono.hpp>
#include <cstddef>
#include <cstdint>

#include "sys/syscalls.hpp"

namespace user::pci {
namespace {
using namespace ulib::literals;
constexpr std::uint64_t ONE_MS = (1_ms).to_ns();

constexpr std::uint16_t PMCSR_OFFSET = 4;
constexpr std::uint16_t PMCSR_STATE_MASK = 0x0003u;
constexpr std::uint16_t PMCSR_PME_STATUS = 1u << 15;

constexpr std::uint16_t PCIE_DEVCTL_OFFSET = 8;
constexpr std::uint16_t PCIE_DEVCTL_INITIATE_FLR = 1u << 15;
constexpr std::uint16_t PCIE_DEVSTS_OFFSET = 10;
constexpr std::uint16_t PCIE_DEVSTS_TRANSACTIONS_PENDING = 1u << 5;

constexpr std::uint16_t AER_UNCORR_STATUS_OFFSET = 0x04;
constexpr std::uint16_t AER_CORR_STATUS_OFFSET = 0x10;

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

[[nodiscard]] bool is_sole_child_of_bridge(const Topology& topo, const DeviceDescriptor& bridge,
                                           Bdf target) noexcept {
  for (const DeviceDescriptor& d : topo.devices()) {
    if (d.bdf.segment == bridge.bdf.segment && d.bdf != target && d.bdf != bridge.bdf &&
        d.bdf.bus >= bridge.secondary_bus && d.bdf.bus <= bridge.subordinate_bus) {
      return false;
    }
  }

  return true;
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

  return {};
}

sys::Result<void> reset_flr(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                            const DeviceCapabilities& caps) noexcept {
  if (!caps.pcie.present() || !caps.pcie.flr_capable) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  // Save BARs and basic config registers before reset wipes them.
  const std::size_t bar_count = (kind == HeaderKind::Endpoint) ? 6 : 2;
  std::array<std::uint32_t, 6> saved_bars{};
  for (std::size_t i = 0; i < bar_count; ++i) {
    const std::uint16_t reg_off = reg::BAR0 + i * sizeof(uint32_t);
    saved_bars[i] = ecam.read<std::uint32_t>(bdf, reg_off).value_or(0);
  }

  const auto saved_cmd = ecam.read<std::uint16_t>(bdf, reg::COMMAND).value_or(0);
  const auto saved_cache_line = ecam.read<std::uint8_t>(bdf, reg::CACHE_LINE_SIZE).value_or(0);
  const auto saved_irq_line = ecam.read<std::uint8_t>(bdf, reg::INTERRUPT_LINE).value_or(0);

  // Quiesce DMA and interrupts.
  const auto quiet = CommandReg{saved_cmd}.without_bus_master().with_interrupt_disable();
  const auto res = ecam.write<std::uint16_t>(bdf, reg::COMMAND, quiet.raw());
  if (!res) [[unlikely]] {
    return res;
  }

  // Wait up to 100ms for in-glight transactions to complete.
  const std::uint16_t devsts_reg = caps.pcie.offset + PCIE_DEVSTS_OFFSET;
  for (int i = 0; i < 100; ++i) {
    const auto sts = ecam.read<std::uint16_t>(bdf, devsts_reg).value_or(0);
    if ((sts & PCIE_DEVSTS_TRANSACTIONS_PENDING) == 0) {
      break;
    }

    (void)sys::time::sleep_for(ONE_MS);
  }

  // Trigger FLR and wait the PCIe-mandated 100 ms recovery period.
  const std::uint16_t devctl_reg = caps.pcie.offset + PCIE_DEVCTL_OFFSET;
  const auto result = ecam.modify<std::uint16_t>(bdf, devctl_reg, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v | PCIE_DEVCTL_INITIATE_FLR);
  });

  if (!result) [[unlikely]] {
    return result;
  }

  (void)sys::time::sleep_for(100 * ONE_MS);

  // Poll until the function stops returning CRS / 0xFFFF (upto 100 ms).
  bool ready = false;
  for (int i = 0; i < 100; ++i) {
    const auto vid = ecam.read<std::uint16_t>(bdf, reg::VENDOR_ID).value_or(INVALID_VENDOR_ID);
    if (vid != INVALID_VENDOR_ID && vid != 0x0001) {
      ready = true;
      break;
    }

    (void)sys::time::sleep_for(ONE_MS);
  }

  if (!ready) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  // Restore BARs and safe command bits (leave BusMaster cleared until driver re-enabled it).
  for (std::size_t i = 0; i < bar_count; ++i) {
    const std::uint16_t reg_off = reg::BAR0 + i * sizeof(uint32_t);
    (void)ecam.write<std::uint32_t>(bdf, reg_off, saved_bars[i]);
  }

  (void)ecam.write<std::uint8_t>(bdf, reg::CACHE_LINE_SIZE, saved_cache_line);
  (void)ecam.write<std::uint8_t>(bdf, reg::INTERRUPT_LINE, saved_irq_line);
  (void)ecam.write<std::uint16_t>(bdf, reg::COMMAND,
                                  CommandReg{saved_cmd}.without_bus_master().raw());

  clear_aer_errors(ecam, bdf, caps);
  return {};
}

void clear_aer_errors(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps) noexcept {
  if (!caps.aer.present()) [[unlikely]] {
    return;
  }

  (void)ecam.write<std::uint32_t>(bdf, caps.aer.offset + AER_UNCORR_STATUS_OFFSET, 0xFFFFFFFF);
  (void)ecam.write<std::uint32_t>(bdf, caps.aer.offset + AER_CORR_STATUS_OFFSET, 0xFFFFFFFF);
}

sys::Result<void> reset_device(const EcamSpace& ecam, const Topology& topo,
                               const DeviceDescriptor& dev) noexcept {
  if (dev.caps.pcie.present() && dev.caps.pcie.flr_capable) {
    return reset_flr(ecam, dev.bdf, dev.kind(), dev.caps);
  }

  // Fallback: Secondary Bus Reset on parent Type 1 bridge if `dev` is its sole descendant.
  if (!dev.has_parent_bridge) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  const DeviceDescriptor* bridge = topo.find(dev.parent_bridge);
  if (bridge == nullptr || bridge->kind() != HeaderKind::PciBridge ||
      !is_sole_child_of_bridge(topo, *bridge, dev.bdf)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  // Save BARs and safe config registers before pulsing SBR.
  const std::size_t bar_count = dev.kind() == HeaderKind::Endpoint ? 6 : 2;
  std::array<std::uint32_t, 6> saved_bars{};
  for (std::size_t i = 0; i < bar_count; ++i) {
    const std::uint16_t off = reg::BAR0 + i * sizeof(std::uint32_t);
    saved_bars[i] = ecam.read<std::uint32_t>(dev.bdf, off).value_or(0);
  }

  const auto saved_cmd = ecam.read<std::uint16_t>(dev.bdf, reg::COMMAND).value_or(0);
  const auto saved_cl = ecam.read<std::uint8_t>(dev.bdf, reg::CACHE_LINE_SIZE).value_or(0);
  const auto saved_irq = ecam.read<std::uint8_t>(dev.bdf, reg::INTERRUPT_LINE).value_or(0);

  (void)ecam.write<std::uint16_t>(
      dev.bdf, reg::COMMAND,
      CommandReg{saved_cmd}.without_bus_master().with_interrupt_disable().raw());

  // Assert SBR for 2 ms, deassert, then wait 100 ms (PCIe Spec Trhfa).
  auto res = ecam.modify<std::uint16_t>(bridge->bdf, BRIDGE_CTRL_REG, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v | BRIDGE_CTRL_SBR);
  });

  if (!res) [[unlikely]] {
    return res;
  }

  (void)sys::time::sleep_for(2 * ONE_MS);

  (void)ecam.modify<std::uint16_t>(bridge->bdf, BRIDGE_CTRL_REG, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v & ~BRIDGE_CTRL_SBR);
  });

  (void)sys::time::sleep_for(100 * ONE_MS);

  bool ready = false;
  for (int i = 0; i < 100; ++i) {
    const auto vid = ecam.read<std::uint16_t>(dev.bdf, reg::VENDOR_ID).value_or(INVALID_VENDOR_ID);
    if (vid != INVALID_VENDOR_ID && vid != 0x0001) {
      ready = true;
      break;
    }

    (void)sys::time::sleep_for(1 * ONE_MS);
  }

  if (!ready) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  for (std::size_t i = 0; i < bar_count; ++i) {
    const std::uint16_t off = reg::BAR0 + i * sizeof(std::uint32_t);
    (void)ecam.write<std::uint32_t>(dev.bdf, off, saved_bars[i]);
  }

  (void)ecam.write<std::uint8_t>(dev.bdf, reg::CACHE_LINE_SIZE, saved_cl);
  (void)ecam.write<std::uint8_t>(dev.bdf, reg::INTERRUPT_LINE, saved_irq);
  (void)ecam.write<std::uint16_t>(dev.bdf, reg::COMMAND,
                                  CommandReg{saved_cmd}.without_bus_master().raw());

  clear_aer_errors(ecam, dev.bdf, dev.caps);
  return {};
}

void tune_pcie_tree(const EcamSpace& ecam, const Topology& topo) noexcept {
  for (const DeviceDescriptor& dev : topo.devices()) {
    if (!dev.caps.pcie.present()) {
      continue;
    }

    // Find the minimum MaxPayloadSize supported along the path from this device to its root port.
    std::uint16_t common_mps = dev.caps.pcie.max_payload_bytes;
    const DeviceDescriptor* cur = &dev;
    for (int depth = 0; depth < 32 && cur->has_parent_bridge; ++depth) {
      const DeviceDescriptor* const parent = topo.find(cur->parent_bridge);
      if (parent == nullptr) {
        break;
      }

      if (parent->caps.pcie.present() && parent->caps.pcie.max_payload_bytes < common_mps) {
        common_mps = parent->caps.pcie.max_payload_bytes;
      }

      cur = parent;
    }

    const std::uint8_t mps_code = encode_payload_size(common_mps);
    if (mps_code == 0xFF) {
      continue;
    }

    const std::uint16_t devctl = dev.caps.pcie.offset + PCIE_DEVCTL_OFFSET;
    (void)ecam.modify<std::uint16_t>(dev.bdf, devctl, [mps_code](std::uint16_t v) {
      std::uint16_t val = (v & ~PCIE_DEVCTL_MPS_MASK);
      val |= std::uint16_t{mps_code} << PCIE_DEVCTL_MPS_SHIFT;
      val |= PCIE_DEVCTL_RELAXED_ORDER;
      return val;
    });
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