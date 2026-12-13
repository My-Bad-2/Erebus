#pragma once

#include <avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "sys/abi.hpp"

namespace user::root {
class ServiceRegistry {
 public:
  static constexpr std::size_t MAX_ENTRIES = 4096;
  static constexpr std::size_t MAX_WAITERS = 4096;
  static constexpr std::size_t MAX_ENTRIES_PER_OWNER = 64;

  explicit ServiceRegistry(sys::CapId endpoint) noexcept : m_endpoint(endpoint) {}
  ServiceRegistry(const ServiceRegistry&) = delete;
  ServiceRegistry& operator=(const ServiceRegistry&) = delete;
  ServiceRegistry(ServiceRegistry&&) = delete;
  ServiceRegistry& operator=(ServiceRegistry&&) = delete;
  ~ServiceRegistry() noexcept;

  void run() noexcept;

 private:
  struct Entry {
    ulib::AvlNode name_node{};
    ulib::AvlNode proto_node{};
    ulib::AvlNode owner_node{};
    ulib::AvlNode tracker_node{};
    rt::registry::NamePayload name{};
    rt::registry::ProtocolId protocol_id{rt::registry::PROTOCOL_NONE};
    std::uint32_t version{1};
    rt::registry::ServiceFlags flags{rt::registry::ServiceFlags::None};
    sys::CapRights client_rights{sys::CapRights::ClientCall};
    std::uint32_t release_owner_op{0};
    sys::CapId endpoint{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
    std::uint64_t seq{0};

    [[nodiscard]] rt::registry::ServiceDesc desc() const noexcept {
      return {
          .name = name,
          .protocol_id = protocol_id,
          .version = version,
          .flags = flags,
          .owner_badge = owner_badge,
      };
    }
  };
  static_assert(std::is_standard_layout_v<Entry>);

  template <ulib::AvlNode Entry::* Member>
  struct EntryMember {
    [[nodiscard]] static const ulib::AvlNode& node(const Entry& item) noexcept {
      return item.*Member;
    }

    [[nodiscard]] static const Entry* item(const ulib::AvlNode* node) noexcept {
      if (node == nullptr) {
        return nullptr;
      }

      const auto offset =
          reinterpret_cast<std::uintptr_t>(&(static_cast<Entry*>(nullptr)->*Member));
      return reinterpret_cast<const Entry*>(reinterpret_cast<const std::byte*>(node) - offset);
    }
  };

  struct ByNameTraits : EntryMember<&Entry::name_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.name.view() < b.name.view();
    }
  };

  struct ByProtocolTraits : EntryMember<&Entry::proto_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.protocol_id != b.protocol_id ? a.protocol_id < b.protocol_id : a.seq < b.seq;
    }
  };

  struct ByOwnerTraits : EntryMember<&Entry::owner_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.owner_badge != b.owner_badge ? a.owner_badge < b.owner_badge : a.seq < b.seq;
    }
  };

  struct TrackerTraits : EntryMember<&Entry::tracker_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.seq < b.seq;
    }
  };

  struct Waiter {
    ulib::AvlNode wait_node{};
    ulib::AvlNode owner_node{};
    rt::registry::NamePayload name{};
    rt::registry::ProtocolId protocol_id{rt::registry::PROTOCOL_NONE};
    std::uint32_t min_version{0};
    std::uint32_t instance_index{0};
    std::uint64_t seq{0};
    sys::CapId reply_cap{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
    bool by_protocol{false};
  };
  static_assert(std::is_standard_layout_v<Waiter>);

  template <ulib::AvlNode Waiter::* Member>
  struct WaiterMember {
    [[nodiscard]] static const ulib::AvlNode& node(const Waiter& item) noexcept {
      return item.*Member;
    }

    [[nodiscard]] static const Waiter* item(const ulib::AvlNode* node) noexcept {
      if (node == nullptr) {
        return nullptr;
      }

      const auto offset =
          reinterpret_cast<std::uintptr_t>(&(static_cast<Waiter*>(nullptr)->*Member));
      return reinterpret_cast<const Waiter*>(reinterpret_cast<const std::byte*>(node) - offset);
    }
  };

  struct NameWaiterTraits : WaiterMember<&Waiter::wait_node> {
    [[nodiscard]] static bool less(const Waiter& a, const Waiter& b) noexcept {
      const std::string_view an = a.name.view();
      const std::string_view bn = b.name.view();
      return an != bn ? an < bn : a.seq < b.seq;
    }
  };

  struct ProtoWaiterTraits : WaiterMember<&Waiter::wait_node> {
    [[nodiscard]] static bool less(const Waiter& a, const Waiter& b) noexcept {
      return a.protocol_id != b.protocol_id ? a.protocol_id < b.protocol_id : a.seq < b.seq;
    }
  };

  struct WaiterOwnerTraits : WaiterMember<&Waiter::owner_node> {
    [[nodiscard]] static bool less(const Waiter& a, const Waiter& b) noexcept {
      return a.owner_badge != b.owner_badge ? a.owner_badge < b.owner_badge : a.seq < b.seq;
    }
  };

  using NameTree = ulib::AvlTree<Entry, ByNameTraits>;
  using ProtocolTree = ulib::AvlTree<Entry, ByProtocolTraits>;
  using OwnerTree = ulib::AvlTree<Entry, ByOwnerTraits>;
  using TrackerTree = ulib::AvlTree<Entry, TrackerTraits>;
  using NameWaiterTree = ulib::AvlTree<Waiter, NameWaiterTraits>;
  using ProtoWaiterTree = ulib::AvlTree<Waiter, ProtoWaiterTraits>;
  using WaiterOwnerTree = ulib::AvlTree<Waiter, WaiterOwnerTraits>;

  sys::CapId m_endpoint;
  NameTree m_by_name{};
  ProtocolTree m_by_protocol{};
  OwnerTree m_by_owner{};
  TrackerTree m_trackers{};
  NameWaiterTree m_name_waiters{};
  ProtoWaiterTree m_proto_waiters{};
  WaiterOwnerTree m_waiters_by_owner{};
  std::size_t m_entry_count{0};
  std::size_t m_tracker_count{0};
  std::size_t m_waiter_count{0};
  std::uint64_t m_next_seq{1};

  [[nodiscard]] Entry* find_by_name(std::string_view name) noexcept;
  [[nodiscard]] Entry* find_by_protocol(rt::registry::ProtocolId protocol_id,
                                        std::uint32_t min_version,
                                        std::uint32_t instance_index) noexcept;
  [[nodiscard]] std::size_t count_owner_entries(std::uint64_t owner_badge) const noexcept;
  void erase_entry(Entry* entry) noexcept;
  void erase_waiter(Waiter* waiter, bool send_abort) noexcept;
  void wake_waiters_for(const Entry& entry) noexcept;

  [[nodiscard]] rt::rpc::Reply register_entry(
      const rt::rpc::Request& req, const rt::registry::RegisterServiceReq& spec) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_register(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_register_service(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_lookup_protocol(const rt::rpc::Request& req,
                                                      bool wait) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_list_services(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_query_trackers(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_unregister_owner(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;
};
}  // namespace user::root
