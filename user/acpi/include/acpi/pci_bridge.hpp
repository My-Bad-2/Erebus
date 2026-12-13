#pragma once

#include "acpi/osal.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"

namespace user::acpi {
class PciBridge {
 public:
  PciBridge() noexcept = default;
  ~PciBridge() noexcept;

  PciBridge(const PciBridge&) = delete;
  PciBridge& operator=(const PciBridge&) = delete;

  [[nodiscard]] osal::PciOps ops() noexcept;

 private:
  [[nodiscard]] sys::CapId ensure_endpoint() noexcept;

  static uacpi_status read_cb(void* ctx, uacpi_pci_address addr, std::size_t offset,
                              std::uint8_t width, std::uint32_t* out_value) noexcept;
  static uacpi_status write_cb(void* ctx, uacpi_pci_address addr, std::size_t offset,
                               std::uint8_t width, std::uint32_t value) noexcept;

  rt::Mutex m_lock{};
  sys::CapId m_pci_ep{sys::NULL_CAP};
  bool m_owns_cap{false};
};
}  // namespace user::acpi