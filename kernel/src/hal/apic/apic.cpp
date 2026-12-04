#include "hal/apic/apic.hpp"

#include <atomic>

#include "hal/smp/cpu_info.hpp"
#include "hal/smp/percpu.hpp"

namespace kernel::hw::apic {
namespace {
constexpr std::uint32_t KVM_FEATURES_LEAF = 0x40000001;
constexpr std::uint32_t KVM_MSI_EXT_DEST_ID = 1u << 15;
constexpr std::uint32_t MSI_BASE = 0xFEE00000;

std::atomic<std::uint32_t> g_max_destination{0};
}  // namespace

std::uint32_t max_direct_destination() noexcept {
  std::uint32_t max = g_max_destination.load(std::memory_order_relaxed);
  if (max == 0) [[unlikely]] {
    const CpuInfo* info = percpu::self()->info;
    const bool extended = info != nullptr && info->hypervisor() == Hypervisor::Kvm &&
                          CpuInfo::query(0x40000000).eax >= KVM_FEATURES_LEAF &&
                          (CpuInfo::query(KVM_FEATURES_LEAF).eax & KVM_MSI_EXT_DEST_ID) != 0;
    max = extended ? 0x7FFF : 0xFF;
    g_max_destination.store(max, std::memory_order_relaxed);
  }

  return max;
}

std::uint32_t msi_address(std::uint32_t apic_id) noexcept {
  return MSI_BASE | ((apic_id & 0xFF) << 12) | (((apic_id >> 8) & 0x7F) << 5);
}
}  // namespace kernel::hw::apic