#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

#include "hal/smp/percpu.hpp"
#include "memory/heap.hpp"
#include "utils/assert.hpp"

namespace kernel::utils::rcu {
using RetireFn = void (*)(void* arg) noexcept;

// Requires: the heap works. Called once, on the BSP.
void initialize() noexcept;

[[gnu::always_inline]] inline void note_quiescent_state() noexcept {
  KASSERT(!hw::percpu::in_rcu_read());
}

class [[nodiscard]] ReadGuard {
 public:
  [[gnu::always_inline]] ReadGuard() noexcept {
    KASSERT(hw::percpu::rcu_depth() < hw::percpu::RCU_DEPTH_MASK);
    hw::percpu::rcu_read_lock();
  }

  [[gnu::always_inline]] ~ReadGuard() noexcept { hw::percpu::rcu_read_unlock(); }

  ReadGuard(const ReadGuard&) = delete ("RCU ReadGuard cannot be copied");
  ReadGuard& operator=(const ReadGuard&) = delete ("RCU ReadGuard cannot be copied");
  ReadGuard(ReadGuard&&) = delete ("RCU ReadGuard cannot be moved");
  ReadGuard& operator=(ReadGuard&&) = delete ("RCU ReadGuard cannot be moved");
};

// Requires: ptr came from the heap (kmalloc(), a KmemCache or `new`) and is unreachable for new
// readers. Not from an NMI.
void retire_raw(void* ptr) noexcept;

// Requires: not from an NMI.
void call_after_grace_period(RetireFn fn, void* arg) noexcept;

template <typename T>
void retire(T* ptr) noexcept {
  static_assert(std::is_nothrow_destructible_v<T>,
                "RCU-retired types must be nothrow destructible");

  if (ptr == nullptr) [[unlikely]] {
    return;
  }

  auto* object = const_cast<std::remove_cv_t<T>*>(ptr);
  if constexpr (std::is_trivially_destructible_v<T>) {
    retire_raw(object);
  } else {
    call_after_grace_period(
        [](void* raw) noexcept {
          auto* doomed = static_cast<std::remove_cv_t<T>*>(raw);
          std::destroy_at(doomed);
          memory::heap::kfree(doomed);
        },
        object);
  }
}

void flush_local_batch() noexcept;

// Requires: the caller is not in a read section, which would wait for itself. Interrupt handlers
// are.
void synchronize() noexcept;
inline void synchronize_expedited() noexcept { synchronize(); }

// Requires: the calling thread can sleep.
void barrier() noexcept;

// Requires: the calling thread can sleep.
std::size_t drain_reclaimable() noexcept;

struct Stats {
  std::uint64_t objects_retired{0};    // Objects and callbacks handed over.
  std::uint64_t objects_reclaimed{0};  // Of those, freed or called.
  std::uint64_t fastpath_batches{0};   // Sealed with nobody reading: nothing to wait for.
  std::uint64_t hyaline_batches{0};    // Sealed with readers to wait for.
  std::uint64_t synchronizes{0};       // Calls to synchronize() that finished.
};

[[nodiscard]] Stats stats() noexcept;
}  // namespace kernel::utils::rcu
