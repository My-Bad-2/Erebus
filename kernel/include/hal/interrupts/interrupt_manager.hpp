#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>

#include "dynamic_vectors.hpp"
#include "interrupts.hpp"
#include "sched/dpc.hpp"
#include "utils/rcu/rcu_ptr.hpp"

namespace kernel::hw::apic {
class IoApicController;
}

namespace kernel::hw::interrupts {
enum class InterruptStatus : std::uint8_t {
  Handled,
  Unhandled,
  YieldRequested,
  ScheduleDPC,  // ISR requests Bottom-Half deferral
};

using Callback = InterruptStatus (*)(const Event&, void* ctx);
using DpcCallback = sched::Dpc::Callback;
using UserFaultHandler = void (*)(const Event& event) noexcept;

class InterruptRegistration {
  friend class InterruptManager;

  // nothing to queue for a handler that does not defer anything.
  [[nodiscard]] constexpr sched::Dpc* deferred_call() noexcept {
    return m_dpc.has_callback() ? &m_dpc : nullptr;
  }

  Callback m_callback{nullptr};
  void* m_ctx{nullptr};
  sched::Dpc m_dpc;

  utils::rcu::Ptr<InterruptRegistration> m_next{};
  bool m_registered{false};  // To catch a registration made twice.

 public:
  constexpr InterruptRegistration(Callback cb, void* ctx, DpcCallback dpc = nullptr) noexcept
      : m_callback(cb), m_ctx(ctx), m_dpc(dpc, ctx) {}

  InterruptRegistration(const InterruptRegistration&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be copied");
  InterruptRegistration& operator=(const InterruptRegistration&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be copied");
  InterruptRegistration(InterruptRegistration&&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be moved");
  InterruptRegistration& operator=(InterruptRegistration&&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be moved");
};

class InterruptManager {
  struct VectorSlot {
    utils::rcu::Ptr<InterruptRegistration> handlers;  // The newest first.
    // Encodes is_level_triggered (bit 8), ioapic_vector (bits 7:0), and higher-half
    // IoApicController* (bits 63:10, shifted from bits 56:3) atomically in one word.
    std::atomic<std::uint64_t> eoi_packed;

    constexpr VectorSlot() noexcept : handlers(nullptr), eoi_packed(0) {}
  };

  // The same on every CPU. The slots of the dynamic range go unused.
  static inline std::array<VectorSlot, IDT_SIZE> s_slots{};
  static inline std::atomic<UserFaultHandler> s_user_fault_handler{nullptr};

  static void handle_exception(const Event& event) noexcept;
  static void handle_nmi(const Event& event) noexcept;

 public:
  static constexpr std::uint8_t FIRST_DYNAMIC_VECTOR = DynamicVectors::FIRST;
  static constexpr std::uint8_t LAST_DYNAMIC_VECTOR = DynamicVectors::LAST;

  static constexpr std::uint32_t MAX_VECTOR_BLOCK = 32;

  [[nodiscard]] static constexpr bool is_dynamic_vector(const std::uint8_t vector) noexcept {
    return vector >= FIRST_DYNAMIC_VECTOR && vector <= LAST_DYNAMIC_VECTOR;
  }

  // Requires: `cpu < smp::possible_cpus()`, and the CPU has its per-CPU area.
  [[nodiscard]] static std::optional<std::uint8_t> allocate_vectors(
      std::uint32_t cpu, std::uint32_t count = 1) noexcept;

  // Requires: nothing is registered on any of them anymore.
  static void free_vectors(std::uint32_t cpu, std::uint8_t first, std::uint32_t count = 1) noexcept;

  // Requires: the vectors are the caller's, from allocate_vectors(), with no handler; reg is not
  // registered anywhere.
  static void register_handler(std::uint32_t cpu, std::uint8_t first, std::uint32_t count,
                               InterruptRegistration* reg) noexcept;

  // Requires: the calling thread can sleep.
  static void unregister_handler(std::uint32_t cpu, std::uint8_t first, std::uint32_t count,
                                 InterruptRegistration* reg) noexcept;

  static void set_eoi_strategy(std::uint8_t vector, bool is_lvl,
                               apic::IoApicController* controller = nullptr) noexcept {
    set_eoi_strategy(vector, is_lvl, controller, vector);
  }

  static void set_eoi_strategy(std::uint8_t vector, bool is_lvl, apic::IoApicController* controller,
                               std::uint8_t ioapic_vector) noexcept;

  // Requires: reg is not registered on any vector, and vector is not a dynamic one.
  static void register_handler(std::uint8_t vector, InterruptRegistration* reg) noexcept;

  // Requires: the calling thread can sleep, and reg is registered on vector.
  static void unregister_handler(std::uint8_t vector, InterruptRegistration* reg) noexcept;

  static void route_event(const Event& event) noexcept;
  static void set_user_fault_handler(UserFaultHandler handler) noexcept {
    s_user_fault_handler.store(handler, std::memory_order_release);
  }
};
}  // namespace kernel::hw::interrupts