#pragma once

#include <containers/avl_tree.hpp>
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
  struct CachedRoute : ulib::AvlNode {
    std::uint64_t key{0};
    rt::acpi::RouteIrqReply reply{};
  };

  struct RouteTraits {
    [[nodiscard]] static bool less(const CachedRoute& a, const CachedRoute& b) noexcept {
      return a.key < b.key;
    }
  };

  using RouteTree = ulib::AvlTree<CachedRoute, RouteTraits>;

  [[nodiscard]] static constexpr std::uint64_t make_key(std::uint16_t segment, std::uint8_t bus,
                                                        std::uint8_t device,
                                                        std::uint8_t pin0) noexcept {
    return (std::uint64_t{segment} << 16) | (std::uint64_t{bus} << 8) |
           (std::uint64_t{device} << 2) | pin0;
  }

  [[nodiscard]] CachedRoute* find_route_locked(std::uint64_t key) noexcept;
  [[nodiscard]] sys::Result<sys::CapId> ensure_endpoint() noexcept;

  rt::Mutex m_lock{};
  sys::CapId m_acpi_ep{sys::NULL_CAP};
  RouteTree m_cache{};
};
}  // namespace user::pci
