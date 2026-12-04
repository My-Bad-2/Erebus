#pragma once

#include <atomic>
#include <cstdint>

#include "utils/logger.hpp"

namespace kernel::memory::vmm {
class RefCount {
  std::atomic<std::uint64_t> m_count;

 public:
  constexpr explicit RefCount(const std::uint64_t initial = 1) noexcept : m_count{initial} {}
  RefCount(const RefCount&) = delete;
  RefCount& operator=(const RefCount&) = delete;

  // Requires: the caller already holds a reference.
  void add_ref() noexcept { m_count.fetch_add(1, std::memory_order_relaxed); }

  [[nodiscard]] bool try_add_ref() noexcept {
    std::uint64_t current = m_count.load(std::memory_order_relaxed);
    while (current != 0) {
      if (m_count.compare_exchange_weak(current, current + 1, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
        return true;
      }
    }

    return false;
  }

  [[nodiscard]] bool drop_ref() noexcept {
    const std::uint64_t prev = m_count.fetch_sub(1, std::memory_order_release);
    if (prev == 1) {
      // Make every other owner's writes visible before the object is torn down.
      std::atomic_thread_fence(std::memory_order_acquire);
      return true;
    }

    if (prev == 0) [[unlikely]] {
      utils::logger::fatal("RefCount: dropped a reference that was never taken\n");
    }

    return false;
  }

  [[nodiscard]] std::uint64_t count() const noexcept {
    return m_count.load(std::memory_order_relaxed);
  }
};
}  // namespace kernel::memory::vmm
