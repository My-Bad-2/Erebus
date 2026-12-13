#include "root/launcher.hpp"
#include "root/service_policy.hpp"
#include "root/supervisors.hpp"
#include "rt/log.hpp"
#include "rt/runtime.hpp"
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
    rt::log::error("failed to start supervisors: {}", sys::to_string(started.error()));
    return;
  }

  root::ServiceContext ctx{};
  if (const auto init = ctx.init(bi); !init) {
    rt::log::error("failed to initialize service context: {}", sys::to_string(init.error()));
    return;
  }

  root::ProcessManager procs{};
  procs.launch_initrd(bi, sup, ctx);
  procs.reap_all(sup.registry_ep);
}
}  // namespace
#endif

int main() noexcept {
  rt::log::set_debug_only(true);
  rt::log::set_tag("root");

  rt::log::info("Hello, World!");

  if (const auto info = sys::mem::info()) {
    const auto [total_bytes, free_bytes, quota_used, quota_limit, quota_available] = *info;
    rt::log::info("total_memory    = {} MiB", total_bytes / 1024 / 1024);
    rt::log::info("free_memory     = {} MiB", free_bytes / 1024 / 1024);
    rt::log::info("quota_used      = {} MiB", quota_used / 1024 / 1024);
    rt::log::info("quota_limit     = {} MiB", quota_limit / 1024 / 1024);
    rt::log::info("quota_available = {} MiB", quota_available / 1024 / 1024);
  } else {
    rt::log::error("mem_info failed: {}", sys::to_string(info.error()));
  }

#ifdef EREBUS_USER_TESTS
  return ktest::run_all();
#else
  if (const sys::BootInfo* const bi = rt::boot_info()) {
    rt::log::info("BootInfo v{} ({} CPUs, {} PCI windows, initrd {} bytes)", bi->version,
                  bi->cpu_count, bi->pci_config_count, bi->initrd_size);
    boot_services(*bi);
  } else {
    rt::log::error("missing or invalid BootInfo");
  }

  return 0;
#endif
}
}  // namespace user
