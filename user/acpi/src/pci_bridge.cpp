#include "acpi/pci_bridge.hpp"

#include <math/maths.hpp>

#include "rt/pci.hpp"
#include "rt/registry.hpp"
#include "rt/runtime.hpp"
#include "sys/syscalls.hpp"

namespace user::acpi {
PciBridge::~PciBridge() noexcept {
  if (m_owns_cap && !m_pci_ep.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_pci_ep);
  }
  m_pci_ep = sys::NULL_CAP;
  m_owns_cap = false;
}

osal::PciOps PciBridge::ops() noexcept {
  return osal::PciOps{
      .ctx = this,
      .read = &PciBridge::read_cb,
      .write = &PciBridge::write_cb,
  };
}

sys::CapId PciBridge::ensure_endpoint() noexcept {
  {
    rt::LockGuard guard{m_lock};
    if (!m_pci_ep.is_null()) [[likely]] {
      return m_pci_ep;
    }
  }

  // Prefer the dedicated non-blocking raw config endpoint granted by root_task; fall back to a
  // non-blocking registry lookup (never blocking under m_lock).
  sys::CapId resolved = sys::NULL_CAP;
  bool owned = false;
  if (const auto* si = rt::startup_info()) {
    resolved = si->find_cap("pci_raw");
  }

  if (resolved.is_null()) {
    if (auto ep = rt::registry::lookup("pci")) {
      resolved = *ep;
      owned = true;
    }
  }

  if (resolved.is_null()) {
    return sys::NULL_CAP;
  }

  rt::LockGuard guard{m_lock};
  if (m_pci_ep.is_null()) {
    m_pci_ep = resolved;
    m_owns_cap = owned;
  } else if (owned) {
    (void)sys::cap::remove(sys::NULL_CAP, resolved);
  }

  return m_pci_ep;
}

uacpi_status PciBridge::read_cb(void* ctx, uacpi_pci_address addr, std::size_t offset,
                                std::uint8_t width, std::uint32_t* out_value) noexcept {
  if (out_value == nullptr || (width != 1 && width != 2 && width != 4) || offset > 4096 - width ||
      !ulib::maths::is_aligned(offset, width)) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  const sys::CapId ep = static_cast<PciBridge*>(ctx)->ensure_endpoint();
  if (ep.is_null()) [[unlikely]] {
    return UACPI_STATUS_NOT_FOUND;
  }

  auto res = rt::pci::Client{ep}.raw_config_read(addr.segment, addr.bus, addr.device, addr.function,
                                                 static_cast<std::uint16_t>(offset), width);
  if (!res) [[unlikely]] {
    // Per ACPI/PCI config semantics, reads to absent functions succeed returning all-1s.
    if (res.error() == sys::Error::NotFound) {
      *out_value = 0xFFFFFFFF;
      return UACPI_STATUS_OK;
    }

    return UACPI_STATUS_INTERNAL_ERROR;
  }

  *out_value = *res;
  return UACPI_STATUS_OK;
}

uacpi_status PciBridge::write_cb(void* ctx, uacpi_pci_address addr, std::size_t offset,
                                 std::uint8_t width, std::uint32_t value) noexcept {
  if ((width != 1 && width != 2 && width != 4) || offset > 4096 - width ||
      !ulib::maths::is_aligned(offset, width)) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  const sys::CapId ep = static_cast<PciBridge*>(ctx)->ensure_endpoint();
  if (ep.is_null()) [[unlikely]] {
    return UACPI_STATUS_NOT_FOUND;
  }

  const auto res =
      rt::pci::Client{ep}.raw_config_write(addr.segment, addr.bus, addr.device, addr.function,
                                           static_cast<std::uint16_t>(offset), width, value);
  if (!res) {
    if (res.error() == sys::Error::NotFound) {
      return UACPI_STATUS_OK;
    }

    return UACPI_STATUS_INTERNAL_ERROR;
  }

  return UACPI_STATUS_OK;
}
}  // namespace user::acpi