#pragma once

#include <cstdint>

#include "pci/caps.hpp"
#include "pci/ecam.hpp"
#include "pci/regs.hpp"
#include "pci/topology.hpp"
#include "sys/errors.hpp"

namespace user::pci {
enum class PowerState : std::uint8_t {
  D0 = 0,
  D1 = 1,
  D2 = 2,
  D3Hot = 3,
};

// Transitions a device between D0 and D3hot (or D1/D2 if advertised), honoring spec delays.
[[nodiscard]] sys::Result<void> set_power_state(const EcamSpace& ecam, Bdf bdf,
                                                const DeviceCapabilities& caps,
                                                PowerState target) noexcept;

[[nodiscard]] sys::Result<PowerState> get_power_state(const EcamSpace& ecam, Bdf bdf,
                                                      const DeviceCapabilities& caps) noexcept;

// Executes a PCIe Function-Level Reset (FLR): quiesces BusMaster & pending transactions,
// triggers FLR, waits the spec-mandated 100 ms, polls CRS completion, and restores BARs & safe
// config state.
[[nodiscard]] sys::Result<void> reset_flr(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                                          const DeviceCapabilities& caps) noexcept;

// Clears RW1C Uncorrectable and Correctable AER error status registers if AER is present.
void clear_aer_errors(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps) noexcept;

// Resets a device via FLR if supported, otherwise falls back to Secondary Bus Reset (SBR)
// on its parent bridge if it is the sole function behind that bridge.
[[nodiscard]] sys::Result<void> reset_device(const EcamSpace& ecam, const Topology& topo,
                                             const DeviceDescriptor& dev) noexcept;

// Programs the largest common MaxPayloadSize across each PCIe root-port -> endpoint path
// and enables Relaxed Ordering. Call once after Topology::scan().
void tune_pcie_tree(const EcamSpace& ecam, const Topology& topo) noexcept;

// Sets DeviceControl.MaxReadRequestSize (128, 256, 512, 1024, 2048, or 4096 bytes).
[[nodiscard]] sys::Result<void> set_mrrs(const EcamSpace& ecam, Bdf bdf,
                                         const DeviceCapabilities& caps,
                                         std::uint16_t bytes) noexcept;
}  // namespace user::pci