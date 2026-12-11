#include "launcher.hpp"

#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <string_view>
#include <utility>
#include <vector.hpp>

#include "rt/process_builder.hpp"
#include "rt/registry.hpp"
#include "rt/tar.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
namespace {
struct UnmapGuard {
  void* ptr{nullptr};
  ~UnmapGuard() noexcept {
    if (ptr != nullptr) {
      (void)sys::mem::unmap(ptr);
    }
  }
};

void drop_spawned_caps(const rt::elf::Spawned& spawned) noexcept {
  (void)sys::cap::remove(sys::NULL_CAP, spawned.thread);
  (void)sys::cap::remove(sys::NULL_CAP, spawned.process);
}
}  // namespace

ProcessManager::~ProcessManager() noexcept {
  while (ChildNode* const node = m_children.first()) {
    m_children.erase(*node);
    drop_spawned_caps(node->spawned);
    delete node;
  }
}

ProcessManager::ChildNode* ProcessManager::find_child(sys::ProcessId pid) noexcept {
  ChildNode* const candidate = m_children.lower_bound(
      pid, [](const ChildNode& item, sys::ProcessId key) noexcept { return item.pid < key; });
  if (candidate != nullptr && candidate->pid == pid) {
    return candidate;
  }

  return nullptr;
}

void ProcessManager::launch_initrd(const sys::BootInfo& bi, const Supervisors& sup,
                                   ServiceContext& ctx) noexcept {
  if (bi.initrd.is_null() || bi.initrd_size == 0) {
    sys::debug::print("root: no initrd present\n");
    return;
  }

  const auto mapped = sys::mem::map_object(bi.initrd, sys::AccessFlags::Read);
  if (!mapped) [[unlikely]] {
    sys::debug::print("root: failed to map initrd: {}\n", sys::to_string(mapped.error()));
    return;
  }

  UnmapGuard unmap_initrd{*mapped};
  const std::span archive{static_cast<const std::byte*>(*mapped), bi.initrd_size};

  // Badge 0 is supervisor (root_task); badge 1 is anonymous ServiceRegistry/service discovery.
  std::uint64_t next_badge = 2;

  const auto parsed = rt::tar::for_each(archive, [&](const rt::tar::Entry& entry) {
    if (!entry.is_regular_file() || !entry.is_safe_path() || !entry.name.ends_with(".elf")) {
      return true;
    }

    std::string_view name = entry.basename();
    name.remove_suffix(4);
    if (name.empty()) {
      return true;
    }

    if (name == "fb" && !bi.has_framebuffer()) {
      return true;
    }

    TrackedService* const tracked_svc = ctx.find_tracked(name);
    if ((tracked_svc != nullptr && tracked_svc->seen) || (name == "acpi" && ctx.acpi_seen)) {
      sys::debug::print("root: skipping duplicate '{}' binary '{}'\n", name, entry.name);
      return true;
    }

    auto* const node = new (std::nothrow_t{}) ChildNode{};
    if (node == nullptr) [[unlikely]] {
      sys::debug::print("root: out of memory before launching '{}'\n", name);
      return true;
    }

    if (tracked_svc != nullptr) {
      tracked_svc->seen = true;
    } else if (name == "acpi") {
      ctx.acpi_seen = true;
    }

    const std::uint64_t badge = next_badge++;
    if (next_badge <= 1) {
      next_badge = 2;
    }

    auto spawned =
        rt::ProcessBuilder::create(name, entry.data).and_then([&](rt::ProcessBuilder&& b) {
          configure_child_caps(b, name, badge, bi, sup, ctx);
          return std::move(b).spawn();
        });

    if (!spawned) [[unlikely]] {
      delete node;
      sys::debug::print("root: failed to launch '{}': {}\n", name, sys::to_string(spawned.error()));
      return true;
    }

    const auto pid = sys::proc::id(spawned->process);
    if (!pid || *pid == 0 || find_child(*pid) != nullptr) [[unlikely]] {
      delete node;
      sys::debug::print("root: failed to query pid for '{}', terminating child\n", name);
      (void)sys::proc::exit(-1, spawned->process);
      drop_spawned_caps(*spawned);
      return true;
    }

    node->pid = *pid;
    node->badge = badge;
    node->spawned = *spawned;
    m_children.insert(*node);

    if (tracked_svc != nullptr) {
      tracked_svc->pid = *pid;
    }

    sys::debug::print("root: launched '{}' (pid {}, entry {:#x})\n", name, *pid, spawned->entry);
    return true;
  });

  if (!parsed) {
    sys::debug::print("root: initrd parse error: {}\n", sys::to_string(parsed.error()));
  }

  ctx.drop_ephemeral();
  ctx.drop_unlaunched();
}

void ProcessManager::cleanup_pid(sys::ProcessId target_pid, ServiceContext& ctx,
                                 sys::CapId registry_ep) noexcept {
  ulib::Vector<sys::ProcessId> worklist;
  if (!worklist.push_back(target_pid)) [[unlikely]] {
    return;
  }

  for (std::size_t idx = 0; idx < worklist.size(); ++idx) {
    const sys::ProcessId pid = worklist[idx];
    ChildNode* const node = find_child(pid);
    if (node == nullptr) {
      continue;
    }

    const std::uint64_t badge = node->badge;
    const rt::elf::Spawned spawned = node->spawned;
    m_children.erase(*node);
    delete node;

    for (TrackedService& svc : ctx.tracked) {
      if (svc.pid == pid) {
        svc.close();
      }
    }

    for (TrackedService& svc : ctx.tracked) {
      if (svc.pid == 0 || svc.ep.is_null()) {
        continue;
      }

      // Non-blocking liveness probe avoids an infinite RPC send if the service died just before
      // this child was reaped; if it is already dead/reaped, close it and enqueue its cleanup.
      int svc_status = 0;
      const auto probe = sys::proc::wait(svc.pid, &svc_status, 1);
      if (!probe && probe.error() == sys::Error::Timeout) {
        svc.release_owner(svc.ep, badge);
      } else {
        const sys::ProcessId dead_pid = svc.pid;
        if (probe) {
          sys::debug::print("root: child pid {} exited with status {}\n", *probe, svc_status);
        }

        svc.close();
        (void)worklist.push_back(dead_pid);
      }
    }

    (void)rt::registry::unpublish_owner(badge, registry_ep);
    drop_spawned_caps(spawned);
  }
}

void ProcessManager::reap_all(ServiceContext& ctx, sys::CapId registry_ep) noexcept {
  while (!m_children.empty()) {
    int status = 0;
    const auto pid = sys::proc::wait(sys::ANY_CHILD, &status);
    if (!pid) {
      if (pid.error() != sys::Error::NotFound) {
        sys::debug::print("root: wait error: {}\n", sys::to_string(pid.error()));
      }

      break;
    }

    sys::debug::print("root: child pid {} exited with status {}\n", *pid, status);
    cleanup_pid(*pid, ctx, registry_ep);
  }

  while (ChildNode* const node = m_children.first()) {
    m_children.erase(*node);
    drop_spawned_caps(node->spawned);
    delete node;
  }
}
}  // namespace user::root
