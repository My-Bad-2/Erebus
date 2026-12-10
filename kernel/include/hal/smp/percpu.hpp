#pragma once

#include <bitfield.hpp>
#include <cstddef>
#include <cstdint>

#include "crypto/random.hpp"
#include "gdt.hpp"
#include "gs.hpp"
#include "hal/apic/lapic.hpp"
#include "hal/interrupts/dynamic_vectors.hpp"
#include "hal/smp/smp.hpp"
#include "hal/timer/timer.hpp"
#include "memory/pmm/pcp_cache.hpp"
#include "memory/vmm/pagemap/tlb.hpp"
#include "sched/dpc.hpp"
#include "sched/numa_domain.hpp"
#include "sched/runqueue.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::sched {
class Thread;
}

namespace kernel::hw {
struct alignas(std::hardware_destructive_interference_size) PerNumaNode {
  std::uint32_t numa_id{0};
  sched::NumaDomain scheduler{};
};

class CpuTopology {
  std::uint64_t m_data;

 public:
  constexpr explicit CpuTopology(const std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint32_t, cpu_id, 0, 32)
  BF_RW(std::uint32_t, numa_node, 32, 32)
};

class CpuContext {
  std::uint64_t m_data;

 public:
  constexpr explicit CpuContext(const std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, ast_flags, 0, 8)       // Work for the way out of an interrupt
  BF_RW(std::uint8_t, preempt_count, 8, 8)   // Preemption depth
  BF_RW(std::uint8_t, softirq_count, 16, 8)  // Deferred work
  BF_RW(std::uint8_t, hardirq_count, 24, 8)  // IRQ nesting
  BF_RW(std::uint8_t, nmi_count, 32, 8)      // NMI nesting
  BF_RW(std::uint8_t, mce_count, 40, 8)      // Machine Check Exception nesting
};

struct alignas(std::hardware_destructive_interference_size) PerCpu {
  PerCpu* self{this};
  PerNumaNode* numa_node{nullptr};
  const CpuInfo* info{nullptr};
  CpuTopology topology{0};
  memory::VirtualAddress stack_top{};   // Kernel stack the CPU was started on.
  sched::Thread* curr_thread{nullptr};  // What the CPU is running; see sched::current().

  std::uint64_t fs_base{~0ul};
  std::uint64_t user_gs_base{~0ul};
  sched::Thread* fpu_owner{nullptr};
  std::uint64_t fpu_seq{0};
  std::uint64_t syscall_stack{0};
  std::uint64_t syscall_scratch{0};
  gdt::GlobalDescriptorTable gdt_table{};

  alignas(std::hardware_destructive_interference_size) CpuContext context{0};
  std::atomic<std::uint32_t> qnode_count{0};

  alignas(std::hardware_destructive_interference_size) std::uint64_t rcu_reader{0};

  // Queue nodes for QSpinlock waiters, one per nesting level. Remote CPUs write to these when
  // they queue behind us, so they get a cache line to themselves.
  alignas(std::hardware_destructive_interference_size)
      std::array<utils::McsNode, utils::QSpinlock::MAX_NESTING> qnodes{};

  alignas(std::hardware_destructive_interference_size) memory::vmm::tlb::PcidManager pcid_manager;
  apic::Lapic lapic;
  crypto::CpuRandomState random{};

  timer::TimerQueue timers{};
  sched::RunQueue runqueue{};
  sched::DpcQueue dpcs{};

  alignas(std::hardware_destructive_interference_size) interrupts::DynamicVectors vectors{};
  constexpr explicit PerCpu() noexcept = default;
};

namespace percpu {
namespace detail {
extern constinit PerCpu bsp;
}  // namespace detail

[[gnu::always_inline]] inline std::uint32_t id() noexcept {
  return READ_PCP(topology).get_cpu_id();
}

[[gnu::always_inline]] inline std::uint32_t numa_node_id() noexcept {
  return READ_PCP(topology).get_numa_node();
}

[[gnu::always_inline]] inline PerCpu* self() noexcept { return READ_PCP(self); }
[[nodiscard]] inline memory::vmm::tlb::PcidManager& pcid_manager() noexcept {
  return self()->pcid_manager;
}

[[nodiscard]] inline apic::Lapic& lapic() noexcept { return self()->lapic; }
[[nodiscard]] inline timer::TimerQueue& timers() noexcept { return self()->timers; }
[[nodiscard]] inline sched::RunQueue& runqueue() noexcept { return self()->runqueue; }
[[nodiscard]] inline sched::Thread* current_thread() noexcept { return READ_PCP(curr_thread); }
inline void set_current_thread(sched::Thread* thread) noexcept { WRITE_PCP(curr_thread, thread); }

// Requires: the CPU is registered with the SMP code, or is the BSP.
[[nodiscard, gnu::always_inline]] inline PerCpu* cpu_area(const std::uint32_t cpu_id) noexcept {
  if (smp::detail::g_cpus) [[likely]] {
    return smp::entry(cpu_id).area;
  }

  return cpu_id == 0 ? &detail::bsp : nullptr;
}

// CPU context
inline constexpr std::size_t CTX_BASE = offsetof(PerCpu, context);
inline constexpr std::size_t AST_BYTE = CTX_BASE + 0;
inline constexpr std::size_t PREEMPT_BYTE = CTX_BASE + 1;
inline constexpr std::size_t SOFTIRQ_BYTE = CTX_BASE + 2;
inline constexpr std::size_t HARDIRQ_BYTE = CTX_BASE + 3;
inline constexpr std::size_t NMI_BYTE = CTX_BASE + 4;
inline constexpr std::size_t MCE_BYTE = CTX_BASE + 5;

// Bytes 1-5 of the context: the preemption count and every interrupt nesting count. Byte 0 holds
// the AST flags and bytes 6-7 are unused.
inline constexpr std::uint64_t CTX_BLOCKERS = 0x0000'FFFF'FFFF'FF00ul;
inline constexpr std::uint64_t CTX_AST_MASK = 0xFFul;

inline constexpr std::uint8_t AST_NEED_RESCHED = 1u << 0;

inline constexpr std::uint8_t AST_DPC_PENDING = 1u << 1;

[[nodiscard, gnu::always_inline]] inline std::uint8_t ast_flags() noexcept {
  return gs::read<AST_BYTE, std::uint8_t>();
}

[[gnu::always_inline]] inline void or_ast(const std::uint8_t mask) noexcept {
  gs::set_bits<AST_BYTE>(mask);
}

[[gnu::always_inline]] inline std::uint8_t fetch_clear_ast(const std::uint8_t mask) noexcept {
  return gs::fetch_clear_bits<AST_BYTE>(mask);
}

[[gnu::always_inline]] inline void request_reschedule() noexcept { or_ast(AST_NEED_RESCHED); }
[[gnu::always_inline]] inline void clear_reschedule() noexcept {
  (void)fetch_clear_ast(AST_NEED_RESCHED);
}

[[nodiscard, gnu::always_inline]] inline bool ast_pending() noexcept {
  const std::uint64_t context = gs::read<CTX_BASE, std::uint64_t>();
  return (context & CTX_AST_MASK) != 0 && (context & CTX_BLOCKERS) == 0;
}

void preempt_schedule() noexcept;
[[gnu::always_inline]] inline void preempt_disable() noexcept { gs::inc<PREEMPT_BYTE, 1>(); }
[[gnu::always_inline]] inline void preempt_enable() noexcept {
  gs::dec<PREEMPT_BYTE, 1>();

  if (ast_pending()) [[unlikely]] {
    preempt_schedule();
  }
}

[[nodiscard, gnu::always_inline]] inline std::uint8_t preempt_count() noexcept {
  return gs::read<PREEMPT_BYTE, std::uint8_t>();
}

[[gnu::always_inline]] inline void softirq_enter() noexcept { gs::inc<SOFTIRQ_BYTE, 1>(); }
[[gnu::always_inline]] inline void softirq_exit() noexcept { gs::dec<SOFTIRQ_BYTE, 1>(); }
[[nodiscard, gnu::always_inline]] inline bool in_softirq() noexcept {
  return gs::read<SOFTIRQ_BYTE, std::uint8_t>() > 0;
}

[[gnu::always_inline]] inline void hardirq_enter() noexcept { gs::inc<HARDIRQ_BYTE, 1>(); }
[[gnu::always_inline]] inline void hardirq_exit() noexcept { gs::dec<HARDIRQ_BYTE, 1>(); }
[[nodiscard, gnu::always_inline]] inline bool in_hardirq() noexcept {
  return gs::read<HARDIRQ_BYTE, std::uint8_t>() > 0;
}

[[gnu::always_inline]] inline void nmi_enter() noexcept { gs::inc<NMI_BYTE, 1>(); }
[[gnu::always_inline]] inline void nmi_exit() noexcept { gs::dec<NMI_BYTE, 1>(); }
[[nodiscard, gnu::always_inline]] inline bool in_nmi() noexcept {
  return gs::read<NMI_BYTE, std::uint8_t>() > 0;
}

[[gnu::always_inline]] inline void mce_enter() noexcept { gs::inc<MCE_BYTE, 1>(); }
[[gnu::always_inline]] inline void mce_exit() noexcept { gs::dec<MCE_BYTE, 1>(); }
[[nodiscard, gnu::always_inline]] inline bool in_mce() noexcept {
  return gs::read<MCE_BYTE, std::uint8_t>() > 0;
}

// The RCU read side. What PerCpu::rcu_reader means, and why entering takes a locked instruction,
// is in utils/rcu/rcu.hpp; use rcu::ReadGuard rather than these.
inline constexpr std::size_t RCU_READER = offsetof(PerCpu, rcu_reader);
inline constexpr std::uint64_t RCU_DEPTH_MASK = 0xFF;
inline constexpr std::uint64_t RCU_SECTION_DONE = RCU_DEPTH_MASK + 1;

[[gnu::always_inline]] inline void rcu_read_lock() noexcept {
  preempt_disable();
  // Only the outermost 0 -> 1 transition needs a locked instruction to order against synchronize().
  const std::uint64_t word = gs::read<RCU_READER, std::uint64_t>();
  if ((word & RCU_DEPTH_MASK) == 0) {
    asm volatile("lock incq %%gs:%c0" : /* No Output */ : "i"(RCU_READER) : "memory", "cc");
  } else {
    gs::inc<RCU_READER, 8>();
  }
}

[[gnu::always_inline]] inline void rcu_read_unlock() noexcept {
  const std::uint64_t word = gs::read<RCU_READER, std::uint64_t>();
  if ((word & RCU_DEPTH_MASK) == 1) {
    gs::add<RCU_READER, 8, static_cast<std::uint32_t>(RCU_SECTION_DONE - 1)>();
  } else {
    gs::dec<RCU_READER, 8>();
  }

  preempt_enable();
}

[[nodiscard, gnu::always_inline]] inline std::uint32_t rcu_depth() noexcept {
  return static_cast<std::uint32_t>(gs::read<RCU_READER, std::uint64_t>() & RCU_DEPTH_MASK);
}

[[nodiscard, gnu::always_inline]] inline bool in_rcu_read() noexcept { return rcu_depth() != 0; }
[[nodiscard, gnu::always_inline]] inline bool in_interrupt() noexcept {
  // Softirq, hardirq, NMI and MCE are bytes 2-5: one 32-bit load covers them.
  return gs::read<SOFTIRQ_BYTE, std::uint32_t>() != 0;
}

[[nodiscard, gnu::always_inline]] inline bool can_sleep() noexcept {
  return (gs::read<CTX_BASE, std::uint64_t>() & CTX_BLOCKERS) == 0;
}

void early_initialize() noexcept;
void install(PerCpu* cpu) noexcept;
}  // namespace percpu
}  // namespace kernel::hw