#pragma once

#include <avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "sys/abi.hpp"

namespace user::root {
class ServiceRegistry {
 public:
  static constexpr std::size_t MAX_ENTRIES = 256;
  static constexpr std::size_t MAX_WAITERS = 256;

  explicit ServiceRegistry(sys::CapId endpoint) noexcept : m_endpoint(endpoint) {}
  ServiceRegistry(const ServiceRegistry&) = delete;
  ServiceRegistry& operator=(const ServiceRegistry&) = delete;
  ServiceRegistry(ServiceRegistry&&) = delete;
  ServiceRegistry& operator=(ServiceRegistry&&) = delete;
  ~ServiceRegistry() noexcept;

  void run() noexcept;

 private:
  struct Entry : ulib::AvlNode {
    rt::registry::NamePayload name{};
    sys::CapId endpoint{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
  };

  struct EntryTraits {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.name.view() < b.name.view();
    }
  };

  struct Waiter : ulib::AvlNode {
    rt::registry::NamePayload name{};
    std::uint64_t seq{0};
    sys::CapId reply_cap{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
  };

  struct WaiterTraits {
    [[nodiscard]] static bool less(const Waiter& a, const Waiter& b) noexcept {
      const std::string_view an = a.name.view();
      const std::string_view bn = b.name.view();
      return an != bn ? an < bn : a.seq < b.seq;
    }
  };

  using EntryTree = ulib::AvlTree<Entry, EntryTraits>;
  using WaiterTree = ulib::AvlTree<Waiter, WaiterTraits>;

  sys::CapId m_endpoint;
  EntryTree m_entries{};
  WaiterTree m_waiters{};
  std::size_t m_entry_count{0};
  std::size_t m_waiter_count{0};
  std::uint64_t m_next_waiter_seq{1};

  [[nodiscard]] Entry* find_entry(std::string_view name) noexcept;
  void wake_waiters(std::string_view name, sys::CapId service_ep) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_unregister_owner(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;
};
}  // namespace user::root
