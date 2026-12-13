#pragma once

#include <uacpi/types.h>

#include <cstddef>
#include <cstdint>

#include "rt/startup.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::acpi::osal {
// Optional PCI config-space backend for AML PCI_Config OperationRegions.
// To be wired once user/pci exposes raw segment:bus:dev:fn config read/write RPCs.
struct PciOps {
  void* ctx{nullptr};
  uacpi_status (*read)(void* ctx, uacpi_pci_address addr, std::size_t offset, std::uint8_t width,
                       std::uint32_t* out_value) noexcept {nullptr};
  uacpi_status (*write)(void* ctx, uacpi_pci_address addr, std::size_t offset, std::uint8_t width,
                        std::uint32_t value) noexcept {nullptr};
};

// Initializes the uACPI OSAL from StartupInfo (rsdp_phys, device_memory, io_port, irq_control)
// and starts the deferred workqueue thread.
[[nodiscard]] sys::Result<void> init(const rt::StartupInfo& info) noexcept;

// Installs or replaces the PCI config-space backend (thread-safe).
void set_pci_ops(const PciOps& ops) noexcept;

// Drains deferred work, stops any installed IRQ threads, and releases tracked MMIO mappings.
void shutdown() noexcept;
}  // namespace user::acpi::osal