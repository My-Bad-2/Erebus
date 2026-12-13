#include "root/launcher.hpp"

#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <string_view>
#include <utility>
#include <vector.hpp>

#include "rt/log.hpp"
#include "rt/process_builder.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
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

struct TrackerTarget {
  std::uint64_t owner_badge{0};
  std::uint32_t release_owner_op{0};
  sys::CapId endpoint{sys::NULL_CAP};
};

void drop_spawned_caps(const rt::elf::Spawned& spawned) noexcept {
  (void)sys::cap::remove(sys::NULL_CAP, spawned.thread);
  (void)sys::cap::remove(sys::NULL_CAP, spawned.process);
}
}  // namespace

ProcessManager::~ProcessManager() noexcept {
  while (ChildNode* node = m_by_pid.first()) {
    m_by_pid.erase(*node);
    m_by_badge.erase(*node);
    drop_spawned_caps(node->spawned);
    delete node;
  }
}

ProcessManager::ChildNode* ProcessManager::find_child_by_pid(sys::ProcessId pid) noexcept {
  ChildNode* candidate = m_by_pid.lower_bound(
      pid, [](const ChildNode& item, sys::ProcessId key) noexcept { return item.pid < key; });
  if (candidate != nullptr && candidate->pid == pid) {
    return candidate;
  }

  return nullptr;
}

ProcessManager::ChildNode* ProcessManager::find_child_by_badge(std::uint64_t badge) noexcept {
  ChildNode* const candidate = m_by_badge.lower_bound(
      badge, [](const ChildNode& item, std::uint64_t key) noexcept { return item.badge < key; });
  if (candidate != nullptr && candidate->badge == badge) {
    return candidate;
  }

  return nullptr;
}

void ProcessManager::launch_initrd(const sys::BootInfo& bi, const Supervisors& sup,
                                   ServiceContext& ctx) noexcept {
  if (bi.initrd.is_null() || bi.initrd_size == 0) {
    rt::log::warn("no initrd present");
    return;
  }

  auto mapped = sys::mem::map_object(bi.initrd, sys::AccessFlags::Read);
  if (!mapped) [[unlikely]] {
    rt::log::error("failed to map initrd: {}", sys::to_string(mapped.error()));
    return;
  }

  UnmapGuard unmap_initrd{*mapped};
  std::span archive{static_cast<const std::byte*>(*mapped), bi.initrd_size};

  // Badge 0 is supervisor (root_task); badge 1 is anonymous ServiceRegistry/service discovery.
  std::uint64_t next_badge = 2;

  auto parsed = rt::tar::for_each(archive, [&](const rt::tar::Entry& entry) {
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

    if (ctx.was_launched(name)) {
      rt::log::warn("skipping duplicate '{}' binary '{}'", name, entry.name);
      return true;
    }

    auto* const node = new (std::nothrow_t{}) ChildNode{};
    if (node == nullptr) [[unlikely]] {
      rt::log::error("out of memory before launching '{}'", name);
      return true;
    }

    ctx.record_launched(name);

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
      rt::log::error("failed to launch '{}': {}", name, sys::to_string(spawned.error()));
      return true;
    }

    const auto pid = sys::proc::id(spawned->process);
    if (!pid || *pid == 0 || find_child_by_pid(*pid) != nullptr) [[unlikely]] {
      delete node;
      rt::log::error("failed to query pid for '{}', terminating child", name);
      (void)sys::proc::exit(-1, spawned->process);
      drop_spawned_caps(*spawned);
      return true;
    }

    node->pid = *pid;
    node->badge = badge;
    node->spawned = *spawned;
    m_by_pid.insert(*node);
    m_by_badge.insert(*node);

    rt::log::info("launched '{}' (pid {}, entry {:#x})", name, *pid, spawned->entry);
    return true;
  });

  if (!parsed) {
    rt::log::error("initrd parse error: {}", sys::to_string(parsed.error()));
  }

  ctx.drop_ephemeral();
}

void ProcessManager::cleanup_pid(sys::ProcessId target_pid, sys::CapId registry_ep) noexcept {
  ulib::Vector<sys::ProcessId> worklist;
  if (!worklist.push_back(target_pid)) [[unlikely]] {
    return;
  }

  for (std::size_t idx = 0; idx < worklist.size(); ++idx) {
    const sys::ProcessId pid = worklist[idx];
    ChildNode* const node = find_child_by_pid(pid);
    if (node == nullptr) {
      continue;
    }

    const std::uint64_t badge = node->badge;
    const rt::elf::Spawned spawned = node->spawned;
    m_by_pid.erase(*node);
    m_by_badge.erase(*node);
    delete node;

    (void)rt::registry::unpublish_owner(badge, registry_ep);

    // Snapshot all active owner-tracking services before dispatching ReleaseOwner RPCs.
    ulib::Vector<TrackerTarget> trackers;
    std::uint32_t cursor = 0;
    while (true) {
      auto batch = rt::registry::query_trackers(cursor, registry_ep);
      if (!batch || batch->count == 0) {
        break;
      }

      for (std::uint32_t i = 0; i < batch->count; ++i) {
        const TrackerTarget target{
            .owner_badge = batch->entries[i].owner_badge,
            .release_owner_op = batch->entries[i].release_owner_op,
            .endpoint = batch->endpoints[i],
        };

        if (!target.endpoint.is_null()) {
          if (!trackers.push_back(target)) {
            (void)sys::cap::remove(sys::NULL_CAP, target.endpoint);
          }
        }
      }

      cursor += batch->count;
      if (cursor >= batch->total) {
        break;
      }
    }

    for (const TrackerTarget& t : trackers) {
      if (ChildNode* svc = find_child_by_badge(t.owner_badge)) {
        // Non-blocking liveness probe avoids an infinite RPC send if the service died just
        // before this child was reaped.
        int svc_status = 0;
        auto probe = sys::proc::wait(svc->pid, &svc_status, 1);
        if (!probe && probe.error() == sys::Error::Timeout) {
          (void)rt::rpc::call_void(t.endpoint, t.release_owner_op,
                                   rt::registry::OwnerPayload{.owner_badge = badge});
        } else {
          if (probe) {
            rt::log::info("child pid {} exited with status {}", *probe, svc_status);
          }

          (void)worklist.push_back(svc->pid);
        }
      }

      (void)sys::cap::remove(sys::NULL_CAP, t.endpoint);
    }

    drop_spawned_caps(spawned);
  }
}

void ProcessManager::reap_all(sys::CapId registry_ep) noexcept {
  while (!m_by_pid.empty()) {
    int status = 0;
    const auto pid = sys::proc::wait(sys::ANY_CHILD, &status);
    if (!pid) {
      if (pid.error() != sys::Error::NotFound) {
        rt::log::error("wait error: {}", sys::to_string(pid.error()));
      }

      break;
    }

    rt::log::info("child pid {} exited with status {}", *pid, status);
    cleanup_pid(*pid, registry_ep);
  }

  while (ChildNode* const node = m_by_pid.first()) {
    m_by_pid.erase(*node);
    m_by_badge.erase(*node);
    drop_spawned_caps(node->spawned);
    delete node;
  }
}
}  // namespace user::root
