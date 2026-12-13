#pragma once

#include <avl_tree.hpp>
#include <cstdint>
#include <type_traits>

#include "rt/blk.hpp"
#include "rt/rpc.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"

namespace user::blk_mgr {
class BlockManagerService {
  struct DriverEntry : ulib::AvlNode {
    std::uint32_t driver_id{0};
    std::uint64_t owner_badge{0};
    sys::CapId endpoint{sys::NULL_CAP};
  };

  struct DriverTraits {
    [[nodiscard]] static bool less(const DriverEntry& a, const DriverEntry& b) noexcept {
      return a.driver_id < b.driver_id;
    }
  };

  struct DeviceEntry {
    ulib::AvlNode global_node{};
    ulib::AvlNode driver_node{};
    std::uint32_t global_id{0};
    std::uint32_t driver_id{0};
    std::uint32_t local_id{0};
    rt::blk::DeviceInfo info{};
    bool needs_probe{false};
  };
  static_assert(std::is_standard_layout_v<DeviceEntry>);

  template <ulib::AvlNode DeviceEntry::* Member>
  struct DeviceMember {
    [[nodiscard]] static const ulib::AvlNode& node(const DeviceEntry& item) noexcept {
      return item.*Member;
    }

    [[nodiscard]] static const DeviceEntry* item(const ulib::AvlNode* node) noexcept {
      if (node == nullptr) {
        return nullptr;
      }

      const auto offset =
          reinterpret_cast<std::uintptr_t>(&(static_cast<DeviceEntry*>(nullptr)->*Member));
      return reinterpret_cast<const DeviceEntry*>(reinterpret_cast<const std::byte*>(node) -
                                                  offset);
    }
  };

  struct DeviceGlobalTraits : DeviceMember<&DeviceEntry::global_node> {
    [[nodiscard]] static bool less(const DeviceEntry& a, const DeviceEntry& b) noexcept {
      return a.global_id < b.global_id;
    }
  };

  struct DeviceDriverTraits : DeviceMember<&DeviceEntry::driver_node> {
    [[nodiscard]] static bool less(const DeviceEntry& a, const DeviceEntry& b) noexcept {
      return a.driver_id != b.driver_id ? a.driver_id < b.driver_id : a.global_id < b.global_id;
    }
  };

  using DriverTree = ulib::AvlTree<DriverEntry, DriverTraits>;
  using DeviceGlobalTree = ulib::AvlTree<DeviceEntry, DeviceGlobalTraits>;
  using DeviceDriverTree = ulib::AvlTree<DeviceEntry, DeviceDriverTraits>;

  sys::CapId m_probe_notif{sys::NULL_CAP};
  rt::Mutex m_lock{};
  std::uint32_t m_next_driver_id{1};
  std::uint32_t m_next_global_id{1};
  DriverTree m_drivers{};
  DeviceGlobalTree m_devices{};
  DeviceDriverTree m_devices_by_driver{};

  [[nodiscard]] DriverEntry* find_driver(std::uint32_t driver_id) noexcept;
  [[nodiscard]] DeviceEntry* find_device(std::uint32_t global_id) noexcept;
  void erase_device(DeviceEntry* dev) noexcept;
  void erase_driver(DriverEntry* drv) noexcept;

 public:
  explicit BlockManagerService(sys::CapId probe_notif) noexcept;
  ~BlockManagerService() noexcept;

  BlockManagerService(const BlockManagerService&) = delete;
  BlockManagerService& operator=(const BlockManagerService&) = delete;

  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;

  // Probes any newly registered disks out-of-process and calls CreateSlice on their drivers.
  // Run from a background worker thread (or synchronously in unit tests) to avoid circular RPC
  // deadlocks with single-threaded drivers during RegisterDriver.
  void probe_pending_disks() noexcept;
};
}  // namespace user::blk_mgr
