#pragma once

#include <optional>

#include "root/registry.hpp"
#include "rt/thread.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::root {
// Owns the registry and fault-monitor endpoints and threads; revokes endpoints before joining
// so blocked supervisor threads unblock cleanly on every exit path.
struct Supervisors {
  sys::CapId registry_ep{sys::NULL_CAP};
  sys::CapId fault_ep{sys::NULL_CAP};
  std::optional<ServiceRegistry> registry{};
  rt::Thread registry_thread{};
  rt::Thread fault_thread{};

  Supervisors() noexcept = default;
  Supervisors(const Supervisors&) = delete;
  Supervisors& operator=(const Supervisors&) = delete;
  ~Supervisors() noexcept { stop(); }

  [[nodiscard]] sys::Result<void> start() noexcept;
  void stop() noexcept;
};
}  // namespace user::root
