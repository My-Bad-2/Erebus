#pragma once

#include <avl_tree.hpp>
#include <cstdint>

#include "rt/elf.hpp"
#include "service_policy.hpp"
#include "supervisors.hpp"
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
  void reap_all(ServiceContext& ctx, sys::CapId registry_ep) noexcept;

 private:
  struct ChildNode : ulib::AvlNode {
    sys::ProcessId pid{0};
    std::uint64_t badge{0};
    rt::elf::Spawned spawned{};
  };

  struct ChildPidTraits {
    [[nodiscard]] static bool less(const ChildNode& a, const ChildNode& b) noexcept {
      return a.pid < b.pid;
    }
  };

  using ChildTree = ulib::AvlTree<ChildNode, ChildPidTraits>;

  ChildTree m_children{};

  [[nodiscard]] ChildNode* find_child(sys::ProcessId pid) noexcept;
  void cleanup_pid(sys::ProcessId target_pid, ServiceContext& ctx, sys::CapId registry_ep) noexcept;
};
}  // namespace user::root
