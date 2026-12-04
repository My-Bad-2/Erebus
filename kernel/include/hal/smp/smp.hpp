#pragma once

#include <atomic>
#include <bit>
#include <cstdint>

#include "boot/boot.hpp"
#include "memory/address.hpp"

namespace kernel::hw {
struct PerCpu;
struct PerNumaNode;
}  // namespace kernel::hw

namespace kernel::hw::smp {
inline constexpr std::uint32_t MAX_CPUS = 1 << 16;
inline constexpr std::uint32_t MAX_NUMA_NODES = 1 << 12;
inline constexpr std::uint32_t INVALID_CPU = ~0u;

enum class CpuState : std::uint8_t {
  Offline,  // Not started yet.
  Booting,  // Started by the BSP and setting itself up.
  Online,   // Takes interrupts and IPIs.
  Failed,   // Did not come up in time. It is left alone, and parks itself if it ever wakes.
  Stopped,  // Parked for good by stop_other_cpus().
};

struct CpuEntry {
  PerCpu* area{nullptr};
  std::uint32_t apic_id{0};        // Physical (x2)APIC ID.
  std::uint32_t logical_dest{0};   // x2APIC logical ID, `cluster << 16 | bit`. 0 in xAPIC mode.
  std::uint32_t acpi_uid{0};       // ACPI processor UID, as found in the MADT.
  std::uint32_t numa_node{0};      // Dense node ID, as used by the PMM.
  std::uint32_t node_slot{0};      // Position among the CPUs of the node, see sched::NumaDomain.
  std::uint8_t nmi_lints{0};       // Bit n set: the MADT wires LINTn to NMI on this CPU.
  std::uint8_t nmi_active_low{0};  // Bit n set: that NMI line is active low.
  std::atomic<CpuState> state{CpuState::Offline};
};

namespace detail {
extern CpuEntry* g_cpus;
extern std::atomic<std::uint64_t>* g_online_mask;
extern std::uint32_t g_mask_words;
extern std::atomic<std::uint32_t> g_online_count;
extern PerNumaNode** g_nodes;
extern std::uint32_t g_node_count;
}  // namespace detail

[[nodiscard]] inline std::uint32_t possible_cpus() noexcept {
  const auto* resp = boot::mp_request.response;
  if (!resp || resp->cpu_count == 0) {
    return 1;
  }

  return resp->cpu_count < MAX_CPUS ? static_cast<std::uint32_t>(resp->cpu_count) : MAX_CPUS;
}

[[nodiscard]] inline std::uint32_t online_cpus() noexcept {
  const std::uint32_t count = detail::g_online_count.load(std::memory_order_acquire);
  return count != 0 ? count : 1;
}

// Requires: `cpu < possible_cpus()` and initialize() has run.
[[nodiscard]] inline CpuEntry& entry(const std::uint32_t cpu) noexcept {
  return detail::g_cpus[cpu];
}

[[nodiscard]] inline std::uint32_t node_count() noexcept { return detail::g_node_count; }

// Requires: `node < node_count()`.
[[nodiscard]] inline PerNumaNode* node_area(const std::uint32_t node) noexcept {
  return detail::g_nodes[node];
}

[[nodiscard]] inline bool is_online(const std::uint32_t cpu) noexcept {
  if (cpu / 64 >= detail::g_mask_words) {
    return false;
  }

  return (detail::g_online_mask[cpu / 64].load(std::memory_order_acquire) >> (cpu % 64)) & 1;
}

template <typename Fn>
void for_each_online(Fn&& fn) noexcept {
  for (std::uint32_t word = 0; word < detail::g_mask_words; ++word) {
    std::uint64_t bits = detail::g_online_mask[word].load(std::memory_order_acquire);

    while (bits != 0) {
      fn(word * 64 + static_cast<std::uint32_t>(std::countr_zero(bits)));
      bits &= bits - 1;
    }
  }
}

[[nodiscard]] bool all_online() noexcept;
[[nodiscard]] bool uses_cluster_destinations() noexcept;
void set_ap_main(void (*main)() noexcept) noexcept;
void initialize(memory::VirtualAddress bsp_stack_top) noexcept;
void stop_other_cpus() noexcept;
bool handle_stop_nmi() noexcept;
}  // namespace kernel::hw::smp
