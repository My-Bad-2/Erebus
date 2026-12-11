#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "rt/process_builder.hpp"
#include "supervisors.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::root {
struct TrackedService {
  std::string_view name{};
  sys::ProcessId pid{0};
  sys::CapId ep{sys::NULL_CAP};
  bool seen{false};
  void (*release_owner)(sys::CapId ep, std::uint64_t badge) noexcept {nullptr};

  void close() noexcept;
};

// Pre-created endpoints for core services so the root task keeps unbadged/private caps without
// startup races.
struct ServiceContext {
  std::array<TrackedService, 2> tracked{};
  sys::CapId pci_raw_ep{sys::NULL_CAP};
  sys::CapId acpi_ep{sys::NULL_CAP};
  bool acpi_seen{false};

  ServiceContext() noexcept = default;
  ServiceContext(ServiceContext&& other) noexcept;
  ServiceContext& operator=(ServiceContext&& other) noexcept;
  ServiceContext(const ServiceContext&) = delete;
  ServiceContext& operator=(const ServiceContext&) = delete;
  ~ServiceContext() noexcept;

  [[nodiscard]] static sys::Result<ServiceContext> create(const sys::BootInfo& bi) noexcept;

  [[nodiscard]] TrackedService* find_tracked(std::string_view name) noexcept;
  void drop_ephemeral() noexcept;
  void drop_unlaunched() noexcept;
};

void configure_child_caps(rt::ProcessBuilder& builder, std::string_view name, std::uint64_t badge,
                          const sys::BootInfo& bi, const Supervisors& sup,
                          const ServiceContext& ctx) noexcept;
}  // namespace user::root
