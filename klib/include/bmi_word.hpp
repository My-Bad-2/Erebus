#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
class BmiWord {
  alignas(8) std::atomic<std::uint64_t> m_mask{~std::uint64_t{0}};

  // `count` ones starting at bit `idx`; `idx + count` must not exceed 64.
  [[nodiscard]] static constexpr std::uint64_t run_mask(const std::uint32_t idx,
                                                        const std::uint32_t count) noexcept {
    return (count >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << count) - 1) << idx;
  }

 public:
  constexpr BmiWord() noexcept = default;

  constexpr explicit BmiWord(const std::uint64_t mask) noexcept : m_mask{mask} {}

  BmiWord(const BmiWord&) = delete;
  BmiWord& operator=(const BmiWord&) = delete;

  void release_bit(const std::uint32_t idx) noexcept {
    [[assume(idx < 64)]];
    m_mask.fetch_or(std::uint64_t{1} << idx, std::memory_order_release);
  }

  void release_contiguous(const std::uint32_t idx, const std::uint32_t count) noexcept {
    [[assume(idx < 64 && count > 0 && idx + count <= 64)]];
    m_mask.fetch_or(run_mask(idx, count), std::memory_order_release);
  }

  [[nodiscard]] bool acquire_specific(const std::uint32_t idx) noexcept {
    [[assume(idx < 64)]];
    const std::uint64_t target = std::uint64_t{1} << idx;
    // Skip exclusive cache-line ownership (LOCK ANDQ) when the bit is already clear.
    if ((m_mask.load(std::memory_order_relaxed) & target) == 0) [[unlikely]] {
      return false;
    }

    return (m_mask.fetch_and(~target, std::memory_order_acq_rel) & target) != 0;
  }

  [[nodiscard]] std::uint32_t acquire_first_free() noexcept {
    std::uint64_t curr = m_mask.load(std::memory_order_relaxed);

    while (curr != 0) {
      if (m_mask.compare_exchange_weak(curr, curr & (curr - 1), std::memory_order_acq_rel,
                                       std::memory_order_relaxed)) [[likely]] {
        return static_cast<std::uint32_t>(std::countr_zero(curr));
      }

      asm volatile("pause");
    }

    return 64;
  }

  [[nodiscard]] std::uint32_t acquire_contiguous(const std::uint32_t count) noexcept {
    [[assume(count > 0 && count <= 64)]];
    const std::uint64_t base_mask =
        count == 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1);
    std::uint64_t curr = m_mask.load(std::memory_order_relaxed);

    while (true) {
      // Bit i of `starts` ends up set when bits i to i + count - 1 of `curr` all are. Each step
      // doubles the length of the runs it tracks, so this takes log2(count) steps.
      std::uint64_t starts = curr;
      for (std::uint32_t covered = 1; covered < count && starts != 0;) {
        const std::uint32_t step = std::min(covered, count - covered);
        starts &= starts >> step;
        covered += step;
      }

      if (starts == 0) [[unlikely]] {
        return 64;
      }

      const auto idx = static_cast<std::uint32_t>(std::countr_zero(starts));
      if (m_mask.compare_exchange_weak(curr, curr & ~(base_mask << idx), std::memory_order_acq_rel,
                                       std::memory_order_relaxed)) [[likely]] {
        return idx;
      }

      asm volatile("pause");
    }
  }

  [[nodiscard]] std::uint64_t snapshot() const noexcept {
    return m_mask.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint32_t free_count() const noexcept {
    return static_cast<std::uint32_t>(std::popcount(snapshot()));
  }

  [[nodiscard]] bool is_full() const noexcept { return snapshot() == 0; }
  [[nodiscard]] bool is_empty() const noexcept { return snapshot() == ~std::uint64_t{0}; }

  std::uint64_t reset(const std::uint64_t new_mask = ~std::uint64_t{0}) noexcept {
    return m_mask.exchange(new_mask, std::memory_order_acq_rel);
  }
};
}  // namespace KLIB_NAMESPACE
