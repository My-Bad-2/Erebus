#pragma once

#include <array>
#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "root/supervisors.hpp"
#include "rt/process_builder.hpp"
#include "rt/registry.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::root {
// Holds transient bootstrap hardware channels and deduplicates initrd binary launches.
class ServiceContext {
 public:
  ServiceContext() noexcept = default;
  ServiceContext(const ServiceContext&) = delete;
  ServiceContext& operator=(const ServiceContext&) = delete;
  ServiceContext(ServiceContext&&) = delete;
  ServiceContext& operator=(ServiceContext&&) = delete;
  ~ServiceContext() noexcept;

  [[nodiscard]] sys::Result<void> init(const sys::BootInfo& bi) noexcept;

  [[nodiscard]] bool was_launched(std::string_view name) const noexcept;
  void record_launched(std::string_view name) noexcept;

  [[nodiscard]] sys::CapId pci_raw_ep() const noexcept { return m_pci_raw_ep; }
  void drop_ephemeral() noexcept;

 private:
  struct LaunchedName : ulib::AvlNode {
    std::array<char, rt::registry::MAX_SERVICE_NAME> buf{};
    std::size_t len{0};

    [[nodiscard]] std::string_view view() const noexcept { return {buf.data(), len}; }
  };

  struct LaunchedTraits {
    [[nodiscard]] static bool less(const LaunchedName& a, const LaunchedName& b) noexcept {
      return a.view() < b.view();
    }
  };

  ulib::AvlTree<LaunchedName, LaunchedTraits> m_launched{};
  sys::CapId m_pci_raw_ep{sys::NULL_CAP};
};

void configure_child_caps(rt::ProcessBuilder& builder, std::string_view name, std::uint64_t badge,
                          const sys::BootInfo& bi, const Supervisors& sup,
                          const ServiceContext& ctx) noexcept;
}  // namespace user::root
