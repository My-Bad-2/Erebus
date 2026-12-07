#include <vector.hpp>

#include "rt/elf.hpp"
#include "rt/runtime.hpp"
#include "rt/tar.hpp"
#include "sys/syscalls.hpp"

#ifdef EREBUS_USER_TESTS
#include "ktest.hpp"
#endif

namespace user {
namespace {
void launch_initrd(const sys::BootInfo& info) noexcept {
  const sys::CapId initrd_cap{info.initrd};
  if (initrd_cap.is_null() || info.initrd_size == 0) {
    sys::debug::print("root: no initrd present\n");
    return;
  }

  auto mapped = sys::mem::map_object(initrd_cap, sys::AccessFlags::Read);
  if (!mapped) {
    sys::debug::print("root: failed to map initrd: {}\n", sys::to_string(mapped.error()));
    return;
  }

  const std::span archive{static_cast<const std::byte*>(*mapped), info.initrd_size};

  ulib::Vector<rt::elf::Spawned> children;
  (void)rt::tar::for_each(archive, [&](const rt::tar::Entry& entry) {
    const bool is_file = (entry.type == '0' || entry.type == '\0');
    if (!is_file || !entry.name.ends_with(".elf")) {
      return true;
    }

    // Strip directory prefix (if any) and ".elf" suffix for the process name.
    std::string_view name = entry.name;
    const std::size_t slash = name.rfind('/');
    if (slash != std::string_view::npos) {
      name.remove_prefix(slash + 1);
    }

    name.remove_suffix(4);

    if (const auto spawned = rt::elf::spawn(name, entry.data)) {
      sys::debug::print("root: launched '{}' (entry {:#x})\n", name, spawned->entry);
      (void)children.push_back(*spawned);
    } else {
      sys::debug::print("root: failed to launch '{}': {}\n", name, sys::to_string(spawned.error()));
    }

    return true;
  });

  (void)sys::mem::unmap(*mapped);

  // Reap children as they exit.
  for (std::size_t i = 0; i < children.size(); ++i) {
    int status = 0;
    if (const auto pid = sys::proc::wait(sys::ANY_CHILD, &status)) {
      sys::debug::print("root: child pid {} exited with status {}\n", *pid, status);
    }
  }

  for (const rt::elf::Spawned& child : children.view()) {
    (void)sys::cap::remove(sys::NULL_CAP, child.thread);
    (void)sys::cap::remove(sys::NULL_CAP, child.process);
  }
}
}  // namespace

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
  // The test image: what the kernel's test run waits for. Its exit status is the verdict.
  return ktest::run_all();
#else
  if (const sys::BootInfo* info = rt::boot_info()) {
    sys::debug::print("root: BootInfo v{} ({} CPUs, {} PCI windows, initrd {} bytes)\n",
                      info->version, info->cpu_count, info->pci_config_count, info->initrd_size);
    launch_initrd(*info);
  } else {
    sys::debug::print("root: missing or invalid BootInfo\n");
  }

  return 0;
#endif
}
}  // namespace user
