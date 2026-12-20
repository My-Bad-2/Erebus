#include "pci/acpi_irq.hpp"

#include <new>

#include "sys/syscalls.hpp"

namespace user::pci {
AcpiIrqRouter::~AcpiIrqRouter() noexcept {
  while (CachedRoute* r = m_cache.first()) {
    m_cache.erase(*r);
    delete r;
  }

  if (!m_acpi_ep.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_acpi_ep);
    m_acpi_ep = sys::NULL_CAP;
  }
}

AcpiIrqRouter::CachedRoute* AcpiIrqRouter::find_route_locked(std::uint64_t key) noexcept {
  CachedRoute* entry = m_cache.lower_bound(
      key, [](const CachedRoute& item, std::uint64_t k) noexcept { return item.key < k; });
  return (entry != nullptr && entry->key == key) ? entry : nullptr;
}

sys::Result<sys::CapId> AcpiIrqRouter::ensure_endpoint() noexcept {
  {
    rt::LockGuard guard{m_lock};
    if (!m_acpi_ep.is_null()) [[likely]] {
      return m_acpi_ep;
    }
  }

  // Non-blocking lookup so PCI never stalls waiting on ACPI during early boot.
  auto client = rt::acpi::Client::connect();
  if (!client) {
    return std::unexpected(client.error());
  }

  rt::LockGuard guard{m_lock};
  if (m_acpi_ep.is_null()) {
    m_acpi_ep = client->endpoint();
  } else {
    (void)sys::cap::remove(sys::NULL_CAP, client->endpoint());
  }

  return m_acpi_ep;
}

sys::Result<rt::acpi::RouteIrqReply> AcpiIrqRouter::route(std::uint16_t segment,
                                                          std::uint8_t root_bus,
                                                          std::uint8_t root_device,
                                                          std::uint8_t pin_1based) noexcept {
  if (root_device >= 32 || pin_1based < 1 || pin_1based > 4) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto pin0 = static_cast<std::uint8_t>(pin_1based - 1);
  const std::uint64_t key = make_key(segment, root_bus, root_device, pin0);

  {
    rt::LockGuard guard{m_lock};
    if (const CachedRoute* entry = find_route_locked(key); entry != nullptr) {
      return entry->reply;
    }
  }

  const auto ep = ensure_endpoint();
  if (!ep) {
    return std::unexpected(ep.error());
  }

  // Perform the IPC call unlocked so concurrent threads (or reentrant RawConfigRead) never block.
  const auto routed = rt::acpi::Client{*ep}.route_pci_irq(segment, root_bus, root_device, pin0);
  if (!routed) {
    if (routed.error() == sys::Error::NotFound || routed.error() == sys::Error::InvalidState) {
      rt::LockGuard guard{m_lock};
      if (m_acpi_ep == *ep) {
        (void)sys::cap::remove(sys::NULL_CAP, m_acpi_ep);
        m_acpi_ep = sys::NULL_CAP;
      }
    }

    return std::unexpected(routed.error());
  }

  {
    rt::LockGuard guard{m_lock};
    if (find_route_locked(key) == nullptr) {
      if (auto* entry = new (std::nothrow_t{}) CachedRoute{}; entry != nullptr) {
        entry->key = key;
        entry->reply = *routed;
        m_cache.insert(*entry);
      }
    }
  }

  return *routed;
}
}  // namespace user::pci