#include "launcher.hpp"
#include "rt/runtime.hpp"
#include "service_policy.hpp"
#include "supervisors.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

#ifdef EREBUS_USER_TESTS
#include "ktest.hpp"
#endif

namespace user {
#ifndef EREBUS_USER_TESTS
namespace {
void boot_services(const sys::BootInfo& bi) noexcept {
  root::Supervisors sup{};
  if (const auto started = sup.start(); !started) {
    sys::debug::print("root: failed to start supervisors: {}\n", sys::to_string(started.error()));
    return;
  }

  auto ctx = root::ServiceContext::create(bi);
  if (!ctx) {
    sys::debug::print("root: failed to create service endpoints: {}\n",
                      sys::to_string(ctx.error()));
    return;
  }

  root::ProcessManager procs{};
  procs.launch_initrd(bi, sup, *ctx);
  procs.reap_all(*ctx, sup.registry_ep);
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
