#include "root/supervisors.hpp"

#include <cstdint>
#include <utility>

#include "root/fault_monitor.hpp"
#include "rt/cap.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
sys::Result<void> Supervisors::start() noexcept {
  const auto reg = sys::cap::create_endpoint();
  if (!reg) [[unlikely]] {
    return std::unexpected(reg.error());
  }

  registry_ep = *reg;

  const auto flt = sys::cap::create_endpoint();
  if (!flt) [[unlikely]] {
    stop();
    return std::unexpected(flt.error());
  }

  fault_ep = *flt;

  registry.emplace(registry_ep);

  auto reg_th = rt::Thread::spawn(
      "registry", [](void* raw) noexcept { static_cast<ServiceRegistry*>(raw)->run(); },
      &*registry);
  if (!reg_th) [[unlikely]] {
    stop();
    return std::unexpected(reg_th.error());
  }

  registry_thread = std::move(*reg_th);

  auto flt_th = rt::Thread::spawn(
      "fault-mon",
      [](void* raw) noexcept {
        const auto ep =
            sys::CapId{static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(raw))};
        run_fault_monitor(ep);
      },
      reinterpret_cast<void*>(static_cast<std::uintptr_t>(fault_ep.raw())));
  if (!flt_th) [[unlikely]] {
    stop();
    return std::unexpected(flt_th.error());
  }

  fault_thread = std::move(*flt_th);

  return {};
}

void Supervisors::stop() noexcept {
  rt::revoke_and_close(registry_ep);
  rt::revoke_and_close(fault_ep);

  if (registry_thread.joinable()) {
    (void)registry_thread.join();
  }

  if (fault_thread.joinable()) {
    (void)fault_thread.join();
  }

  registry.reset();
}
}  // namespace user::root
