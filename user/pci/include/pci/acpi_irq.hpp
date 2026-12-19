#pragma once

#include <containers/vector.hpp>
#include <cstdint>

#include "rt/acpi.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::pci {
// Lazy, thread-safe, cached client for resolving PCI INTx pins via the "acpi" service's _PRT.
// Never blocks on ServiceRegistry during PCI startup (uses non-blocking lookup on demand).
class AcpiIrqRouter {
 public:
  static constexpr std::size_t MAX_CACHED_ROUTES = 128;

  AcpiIrqRouter() noexcept = default;
  ~AcpiIrqRouter() noexcept;

  AcpiIrqRouter(const AcpiIrqRouter&) = delete;
  AcpiIrqRouter& operator=(const AcpiIrqRouter&) = delete;

  // Resolves a root-bus PCI INTx pin (pin_1based: 1 = INTA# .. 4 = INTD#) to an IOAPIC GSI + flags.
  [[nodiscard]] sys::Result<rt::acpi::RouteIrqReply> route(std::uint16_t segment,
                                                           std::uint8_t root_bus,
                                                           std::uint8_t root_device,
                                                           std::uint8_t pin_1based) noexcept;

 private:
  struct CachedRoute {
    std::uint16_t segment{0};
    std::uint8_t bus{0};
    std::uint8_t device{0};
    std::uint8_t pin{0};  // 0-based (0..3)
    rt::acpi::RouteIrqReply reply{};
  };

  [[nodiscard]] sys::Result<sys::CapId> ensure_endpoint() noexcept;

  rt::Mutex m_lock{};
  sys::CapId m_acpi_ep{sys::NULL_CAP};
  ulib::Vector<CachedRoute> m_cache{};
};
}  // namespace user::pci
