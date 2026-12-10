#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <vector.hpp>

#include "fault_monitor.hpp"
#include "registry.hpp"
#include "rt/elf.hpp"
#include "rt/pci.hpp"
#include "rt/process_builder.hpp"
#include "rt/runtime.hpp"
#include "rt/tar.hpp"
#include "rt/thread.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

#ifdef EREBUS_USER_TESTS
#include "ktest.hpp"
#endif

namespace user {
#ifndef EREBUS_USER_TESTS
namespace {
struct Child {
  sys::ProcessId pid{0};
  std::uint64_t badge{0};
  rt::elf::Spawned spawned{};
};

void boot_services(const sys::BootInfo& bi) noexcept {
  auto registry_ep = sys::cap::create_endpoint();
  if (!registry_ep) {
    sys::debug::print("root: failed to create registry endpoint\n");
    return;
  }

  auto fault_ep = sys::cap::create_endpoint();
  if (!fault_ep) {
    (void)sys::cap::remove(sys::NULL_CAP, *registry_ep);
    sys::debug::print("root: failed to create fault endpoint\n");
    return;
  }

  root::ServiceRegistry registry{*registry_ep};
  auto registry_thread = rt::Thread::spawn(
      "registry", [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); },
      &registry);

  auto fault_thread = rt::Thread::spawn(
      "fault-mon",
      [](void* raw) noexcept {
        const auto ep =
            sys::CapId{static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(raw))};
        root::run_fault_monitor(ep);
      },
      reinterpret_cast<void*>(static_cast<std::uintptr_t>(fault_ep->raw())));

  // Revoke and close endpoints first so blocked supervisor threads unblock and join cleanly on
  // every exit path.
  const auto stop_supervisors = [&] {
    if (!registry_ep->is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, *registry_ep);
      (void)sys::cap::remove(sys::NULL_CAP, *registry_ep);
      *registry_ep = sys::NULL_CAP;
    }

    if (!fault_ep->is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, *fault_ep);
      (void)sys::cap::remove(sys::NULL_CAP, *fault_ep);
      *fault_ep = sys::NULL_CAP;
    }

    if (registry_thread && registry_thread->joinable()) {
      (void)registry_thread->join();
    }

    if (fault_thread && fault_thread->joinable()) {
      (void)fault_thread->join();
    }
  };

  if (!registry_thread || !fault_thread) {
    sys::debug::print("root: failed to start supervisor threads\n");
    stop_supervisors();
    return;
  }

  if (bi.initrd.is_null() || bi.initrd_size == 0) {
    sys::debug::print("root: no initrd present\n");
    stop_supervisors();
    return;
  }

  const auto mapped = sys::mem::map_object(bi.initrd, sys::AccessFlags::Read);
  if (!mapped) {
    sys::debug::print("root: failed to map initrd: {}\n", sys::to_string(mapped.error()));
    stop_supervisors();
    return;
  }

  const std::span archive{static_cast<const std::byte*>(*mapped), bi.initrd_size};

  ulib::Vector<Child> children;
  // Badge 0 is reserved for supervisor (root_task); badge 1 is reserved for anonymous
  // ServiceRegistry discovery so per-child badges >= 2 stay isolated.
  std::uint64_t next_badge = 2;

  // Pre-create core service endpoints so root_task retains unbadged/private caps without an
  // ordering race during startup.
  auto pci_ep = sys::cap::create_endpoint();
  auto pci_raw_ep = sys::cap::create_endpoint();
  auto acpi_ep = sys::cap::create_endpoint();
  sys::ProcessId pci_pid = 0;
  bool pci_seen = false;
  bool acpi_seen = false;

  const auto parsed = rt::tar::for_each(archive, [&](const rt::tar::Entry& entry) {
    if (!entry.is_regular_file() || !entry.is_safe_path() || !entry.name.ends_with(".elf")) {
      return true;
    }

    std::string_view name = entry.basename();
    name.remove_suffix(4);
    if (name.empty()) {
      return true;
    }

    if ((name == "pci" && pci_seen) || (name == "acpi" && acpi_seen)) {
      sys::debug::print("root: skipping duplicate '{}' binary '{}'\n", name, entry.name);
      return true;
    }
    if (name == "pci") {
      pci_seen = true;
    } else if (name == "acpi") {
      acpi_seen = true;
    }

    const std::uint64_t badge = next_badge++;
    auto spawned =
        rt::ProcessBuilder::create(name, entry.data).and_then([&](rt::ProcessBuilder&& b) {
          b.with_fault_endpoint(*fault_ep, badge)
              .with_registry(*registry_ep, sys::CapRights::ClientCall | sys::CapRights::Grant,
                             badge);

          if (name == "pci") {
            b.grant_cap("iommu", bi.iommu)
                .grant_cap("irq_control", bi.irq_control)
                .grant_cap("device_memory", bi.device_memory)
                .grant_pci_configs(bi);

            if (pci_ep) {
              b.grant_cap("service_ep", *pci_ep, sys::CapRights::ServerEndpoint);
            }
            if (pci_raw_ep) {
              b.grant_cap("raw_ep", *pci_raw_ep, sys::CapRights::ServerEndpoint);
            }
          } else if (pci_ep && !pci_ep->is_null()) {
            // Give each non-PCI child a badged discovery cap so ReleaseOwner tracks its claims.
            b.grant_cap("pci", *pci_ep, sys::CapRights::ClientCall | sys::CapRights::Grant, badge);
          }

          if (name == "acpi") {
            b.with_rsdp(bi.rsdp_phys)
                .grant_cap("device_memory", bi.device_memory)
                .grant_cap("io_port", bi.io_port)
                .grant_cap("irq_control", bi.irq_control);

            if (acpi_ep) {
              b.grant_cap("service_ep", *acpi_ep, sys::CapRights::ServerEndpoint);
            }

            if (pci_raw_ep) {
              b.grant_cap("pci_raw", *pci_raw_ep, sys::CapRights::ClientCall);
            }
          }

          return std::move(b).spawn();
        });

    if (spawned) {
      const auto child_pid = sys::proc::id(spawned->process);
      const Child rec{
          .pid = child_pid.value_or(0),
          .badge = badge,
          .spawned = *spawned,
      };

      if (!children.push_back(rec)) {
        sys::debug::print("root: out of memory tracking '{}', terminating child\n", name);
        (void)sys::proc::exit(-1, spawned->process);
        (void)sys::cap::remove(sys::NULL_CAP, spawned->thread);
        (void)sys::cap::remove(sys::NULL_CAP, spawned->process);
      } else {
        if (name == "pci") {
          pci_pid = rec.pid;
        }

        sys::debug::print("root: launched '{}' (pid {}, entry {:#x})\n", name, rec.pid,
                          spawned->entry);
      }
    } else {
      sys::debug::print("root: failed to launch '{}': {}\n", name, sys::to_string(spawned.error()));
    }

    return true;
  });

  if (pci_raw_ep && !pci_raw_ep->is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, *pci_raw_ep);
  }
  if (acpi_ep && !acpi_ep->is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, *acpi_ep);
  }

  if (!parsed) {
    sys::debug::print("root: initrd parse error: {}\n", sys::to_string(parsed.error()));
  }

  (void)sys::mem::unmap(*mapped);

  // Drop pci_ep immediately if pci.elf wasn't present or failed to launch.
  if (pci_pid == 0 && pci_ep && !pci_ep->is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, *pci_ep);
    *pci_ep = sys::NULL_CAP;
  }

  const auto cleanup_child = [&](const sys::ProcessId target_pid, auto& self_ref) -> void {
    for (std::size_t i = 0; i < children.size(); ++i) {
      if (children[i].pid != target_pid) {
        continue;
      }

      const std::uint64_t badge = children[i].badge;
      const rt::elf::Spawned spawned = children[i].spawned;
      children.swap_erase(children.begin() + i);

      if (target_pid == pci_pid) {
        if (pci_ep && !pci_ep->is_null()) {
          (void)sys::cap::remove(sys::NULL_CAP, *pci_ep);
          *pci_ep = sys::NULL_CAP;
        }
        pci_pid = 0;
      } else if (pci_pid != 0 && pci_ep && !pci_ep->is_null()) {
        // Non-blocking liveness probe avoids an infinite RPC send if pci.elf died just before this
        // child was reaped; if pci.elf is already a zombie, reap it first instead.
        int pci_status = 0;
        const auto probe = sys::proc::wait(pci_pid, &pci_status, 1);
        if (!probe && probe.error() == sys::Error::Timeout) {
          (void)rt::pci::Client{*pci_ep}.release_owner(badge);
        } else {
          if (probe) {
            sys::debug::print("root: child pid {} exited with status {}\n", *probe, pci_status);
          }
          self_ref(pci_pid, self_ref);
        }
      }

      (void)rt::registry::unpublish_owner(badge, *registry_ep);
      (void)sys::cap::remove(sys::NULL_CAP, spawned.thread);
      (void)sys::cap::remove(sys::NULL_CAP, spawned.process);
      return;
    }
  };

  // Reap all launched children (and any zombies from aborted spawns) until none remain.
  while (!children.empty()) {
    int status = 0;
    const auto pid = sys::proc::wait(sys::ANY_CHILD, &status);
    if (!pid) {
      if (pid.error() != sys::Error::NotFound) {
        sys::debug::print("root: wait error: {}\n", sys::to_string(pid.error()));
      }

      break;
    }

    sys::debug::print("root: child pid {} exited with status {}\n", *pid, status);
    cleanup_child(*pid, cleanup_child);
  }

  stop_supervisors();

  if (pci_ep && !pci_ep->is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, *pci_ep);
    *pci_ep = sys::NULL_CAP;
  }

  // Clean up any remaining handles if the wait loop exited early on an error.
  for (const Child& child : children.view()) {
    (void)sys::cap::remove(sys::NULL_CAP, child.spawned.thread);
    (void)sys::cap::remove(sys::NULL_CAP, child.spawned.process);
  }
}
}  // namespace
#endif

int main() noexcept {
  sys::debug::print("Hello, World!\n");

  if (const auto info = sys::mem::info()) {
    const auto [total_bytes, free_bytes, quota_used, quota_limit, quota_available] = *info;
    sys::debug::print("total_memory    = {} MiB\n", total_bytes / 1024 / 1024);
    sys::debug::print("free_memory     = {} MiB\n", free_bytes / 1024 / 1024);
    sys::debug::print("quota_used      = {} MiB\n", quota_used / 1024 / 1024);
    sys::debug::print("quota_limit     = {} MiB\n", quota_limit / 1024 / 1024);
    sys::debug::print("quota_available = {} MiB\n", quota_available / 1024 / 1024);
  } else {
    sys::debug::print("mem_info failed: {}\n", sys::to_string(info.error()));
  }

#ifdef EREBUS_USER_TESTS
  return ktest::run_all();
#else
  if (const sys::BootInfo* const bi = rt::boot_info()) {
    sys::debug::print("root: BootInfo v{} ({} CPUs, {} PCI windows, initrd {} bytes)\n",
                      bi->version, bi->cpu_count, bi->pci_config_count, bi->initrd_size);
    boot_services(*bi);
  } else {
    sys::debug::print("root: missing or invalid BootInfo\n");
  }

  return 0;
#endif
}
}  // namespace user
