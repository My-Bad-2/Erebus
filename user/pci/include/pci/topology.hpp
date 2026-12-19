#pragma once

#include <containers/vector.hpp>
#include <cstdint>
#include <span>

#include "pci/bar.hpp"
#include "pci/caps.hpp"
#include "pci/ecam.hpp"
#include "pci/regs.hpp"
#include "rt/pci.hpp"
#include "sys/errors.hpp"

namespace user::pci {
struct DeviceDescriptor {
  Bdf bdf{};
  std::uint16_t vendor_id{0};
  std::uint16_t device_id{0};
  std::uint16_t subsystem_vendor_id{0};
  std::uint16_t subsystem_id{0};
  std::uint8_t class_code{0};
  std::uint8_t subclass{0};
  std::uint8_t prog_if{0};
  std::uint8_t revision_id{0};
  std::uint8_t header_type{0};
  std::uint8_t interrupt_pin{0};
  std::uint8_t interrupt_line{0};
  bool has_capabilities{false};
  bool ari_capable{false};

  // Populated for HeaderKind::PciBridge (Type 1).
  std::uint8_t primary_bus{0};
  std::uint8_t secondary_bus{0};
  std::uint8_t subordinate_bus{0};

  std::uint8_t cap_ptr{0};  // 4-byte aligned head of standard capability list (0 if none).
  bool has_parent_bridge{false};
  Bdf parent_bridge{};  // Innermost enclosing Type 1 bridge on this segment.

  DeviceCapabilities caps{};
  BarSet bars{};

  [[nodiscard]] constexpr HeaderKind kind() const noexcept { return header_kind(header_type); }
};

struct DeviceFilter {
  std::uint16_t vendor_id{rt::pci::ANY_U16};
  std::uint16_t device_id{rt::pci::ANY_U16};
  std::uint8_t class_code{rt::pci::ANY_U8};
  std::uint8_t subclass{rt::pci::ANY_U8};
  std::uint8_t prog_if{rt::pci::ANY_U8};

  [[nodiscard]] constexpr bool matches(const DeviceDescriptor& d) const noexcept {
    return (vendor_id == rt::pci::ANY_U16 || d.vendor_id == vendor_id) &&
           (device_id == rt::pci::ANY_U16 || d.device_id == device_id) &&
           (class_code == rt::pci::ANY_U8 || d.class_code == class_code) &&
           (subclass == rt::pci::ANY_U8 || d.subclass == subclass) &&
           (prog_if == rt::pci::ANY_U8 || d.prog_if == prog_if);
  }
};

struct SwizzledIntx {
  Bdf root_device{};        // Device on the root bus (or root bridge) where the swizzled pin lands.
  std::uint8_t root_pin{};  // 1=INTA ... 4=INTD (0 if device uses no INTx pin).
};

class Topology {
 public:
  [[nodiscard]] static sys::Result<Topology> scan(const EcamSpace& ecam) noexcept;
  [[nodiscard]] std::span<const DeviceDescriptor> devices() const noexcept {
    return m_devices.view();
  }

  // Binary-search lookup by BDF.
  [[nodiscard]] const DeviceDescriptor* find(Bdf bdf) const noexcept;

  [[nodiscard]] SwizzledIntx swizzle_intx(const DeviceDescriptor& dev) const noexcept;
  [[nodiscard]] bool bar_page_overlaps_other(Bdf owner, std::uint64_t phys_page_start,
                                             std::uint64_t phys_page_end) const noexcept;
  [[nodiscard]] sys::Result<void> upsert_device(DeviceDescriptor&& desc) noexcept;
  void remove_device(Bdf bdf) noexcept;

  // Iterates all devices matching `filter`; stops early if `fn` returns false.
  template <typename Fn>
  void for_each_matching(const DeviceFilter& filter, Fn&& fn) const noexcept {
    for (const DeviceDescriptor& dev : m_devices.view()) {
      if (filter.matches(dev) && !fn(dev)) {
        break;
      }
    }
  }

 private:
  ulib::Vector<DeviceDescriptor> m_devices{};
};
}  // namespace user::pci