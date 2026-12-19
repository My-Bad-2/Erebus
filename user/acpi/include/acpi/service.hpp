#pragma once

#include <uacpi/event.h>
#include <uacpi/types.h>

#include <containers/vector.hpp>
#include <cstdint>

#include "rt/acpi.hpp"
#include "rt/rpc.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"

namespace user::acpi {
class AcpiService {
 public:
  static constexpr std::size_t MAX_SUBSCRIBERS = 16;

  AcpiService() noexcept = default;
  ~AcpiService() noexcept;

  AcpiService(const AcpiService&) = delete;
  AcpiService& operator=(const AcpiService&) = delete;

  // Installs Power/Sleep button fixed-event handlers.
  void install_event_handlers() noexcept;

  // Main RPC dispatch entry point for rt::rpc::Server.
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Reader& req) noexcept;

 private:
  struct Subscriber {
    std::uint64_t owner_badge{0};
    sys::CapId power_cap{sys::NULL_CAP};
    sys::CapId sleep_cap{sys::NULL_CAP};
    std::uint64_t mask{0};
  };

  static void destroy_subscriber(Subscriber& s) noexcept;

  [[nodiscard]] static rt::rpc::Reply handle_get_info() noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_route_pci_irq(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_list_devices(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_find_by_hid(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_get_resources(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_eval_integer(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_set_power_state(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_get_table(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_subscribe(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_unsubscribe(const rt::rpc::Reader& req) noexcept;

  void notify_event(std::uint64_t event_bit) noexcept;

  static uacpi_interrupt_ret on_power_button(uacpi_handle ctx) noexcept;
  static uacpi_interrupt_ret on_sleep_button(uacpi_handle ctx) noexcept;
  static uacpi_status on_power_button_notify(uacpi_handle ctx, uacpi_namespace_node* node,
                                             uacpi_u64 value) noexcept;
  static uacpi_status on_sleep_button_notify(uacpi_handle ctx, uacpi_namespace_node* node,
                                             uacpi_u64 value) noexcept;

  rt::Mutex m_sub_lock{};
  ulib::Vector<Subscriber> m_subscribers{};
  ulib::Vector<uacpi_namespace_node*> m_power_button_nodes{};
  ulib::Vector<uacpi_namespace_node*> m_sleep_button_nodes{};
  bool m_fixed_events_installed{false};
};
}  // namespace user::acpi