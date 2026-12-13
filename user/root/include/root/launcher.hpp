#pragma once

#include <avl_tree.hpp>
#include <cstdint>
#include <type_traits>

#include "root/service_policy.hpp"
#include "root/supervisors.hpp"
#include "rt/elf.hpp"
#include "sys/abi.hpp"

namespace user::root {
class ProcessManager {
 public:
  ProcessManager() noexcept = default;
  ProcessManager(const ProcessManager&) = delete;
  ProcessManager& operator=(const ProcessManager&) = delete;
  ProcessManager(ProcessManager&&) = delete;
  ProcessManager& operator=(ProcessManager&&) = delete;
  ~ProcessManager() noexcept;

  void launch_initrd(const sys::BootInfo& bi, const Supervisors& sup, ServiceContext& ctx) noexcept;
  void reap_all(sys::CapId registry_ep) noexcept;

 private:
  struct ChildNode {
    ulib::AvlNode pid_node{};
    ulib::AvlNode badge_node{};
    sys::ProcessId pid{0};
    std::uint64_t badge{0};
    rt::elf::Spawned spawned{};
  };
  static_assert(std::is_standard_layout_v<ChildNode>);

  template <ulib::AvlNode ChildNode::* Member>
  struct ChildMember {
    [[nodiscard]] static const ulib::AvlNode& node(const ChildNode& item) noexcept {
      return item.*Member;
    }

    [[nodiscard]] static const ChildNode* item(const ulib::AvlNode* node) noexcept {
      if (node == nullptr) {
        return nullptr;
      }

      auto offset = reinterpret_cast<std::uintptr_t>(&(static_cast<ChildNode*>(nullptr)->*Member));
      return reinterpret_cast<const ChildNode*>(reinterpret_cast<const std::byte*>(node) - offset);
    }
  };

  struct ChildPidTraits : ChildMember<&ChildNode::pid_node> {
    [[nodiscard]] static bool less(const ChildNode& a, const ChildNode& b) noexcept {
      return a.pid < b.pid;
    }
  };

  struct ChildBadgeTraits : ChildMember<&ChildNode::badge_node> {
    [[nodiscard]] static bool less(const ChildNode& a, const ChildNode& b) noexcept {
      return a.badge < b.badge;
    }
  };

  using PidTree = ulib::AvlTree<ChildNode, ChildPidTraits>;
  using BadgeTree = ulib::AvlTree<ChildNode, ChildBadgeTraits>;

  PidTree m_by_pid{};
  BadgeTree m_by_badge{};

  [[nodiscard]] ChildNode* find_child_by_pid(sys::ProcessId pid) noexcept;
  [[nodiscard]] ChildNode* find_child_by_badge(std::uint64_t badge) noexcept;
  void cleanup_pid(sys::ProcessId target_pid, sys::CapId registry_ep) noexcept;
};
}  // namespace user::root
