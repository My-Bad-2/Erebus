#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <bmi_word.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "core/errors.hpp"

namespace kernel::sched {
enum class Sharing : std::uint8_t {
  Core,     // One core: SMT siblings.
  Cluster,  // A mid-level cache, or a module.
  Cache,    // The last-level cache.
  Package,  // The same chip.
};

inline constexpr std::uint32_t SHARING_LEVELS = 4;

struct CpuPlacement {
  std::uint32_t cpu;
  std::uint32_t core;
  std::uint32_t cluster{0};
  std::uint32_t cache{0};
  std::uint32_t package{0};
};

struct SlotSpan {
  std::uint32_t first{0};
  std::uint32_t count{0};

  [[nodiscard]] constexpr bool contains(const std::uint32_t slot) const noexcept {
    return slot - first < count;
  }

  [[nodiscard]] constexpr bool operator==(const SlotSpan&) const noexcept = default;
};

class NumaDomain {
  static constexpr std::uint32_t BITS_PER_WORD = 64;

  struct Slot {
    std::uint32_t cpu;
    std::uint32_t core;
    std::uint32_t capacity;
    std::array<SlotSpan, SHARING_LEVELS> groups;
  };

  struct alignas(std::hardware_destructive_interference_size) Core {
    std::atomic<std::uint32_t> busy;  // Siblings that are not idle.
    std::uint32_t first_slot;
    std::uint32_t siblings;
  };

  std::uint32_t m_node_id{0};
  std::uint32_t m_cpu_count{0};
  std::uint32_t m_core_count{0};
  std::uint32_t m_words{0};
  std::uint32_t m_neighbor_count{0};
  std::atomic<std::uint32_t> m_top_capacity{0};
  std::atomic<bool> m_mixed_capacity{false};

  Slot* m_slots{nullptr};
  Core* m_cores{nullptr};
  klib::BmiWord* m_idle_cpus{nullptr};   // By slot. Set: idle, and up for grabs.
  klib::BmiWord* m_idle_cores{nullptr};  // By core. Set: every sibling is idle.
  klib::BmiWord* m_overloaded{nullptr};  // By slot. Set: has a thread to spare.
  const std::uint32_t* m_neighbors{nullptr};

  std::size_t m_storage_order{0};
  void* m_storage{nullptr};

  [[nodiscard]] static constexpr std::uint32_t word_of(const std::uint32_t index) noexcept {
    return index / BITS_PER_WORD;
  }

  [[nodiscard]] static constexpr std::uint32_t bit_of(const std::uint32_t index) noexcept {
    return index % BITS_PER_WORD;
  }

  void note_busy(std::uint32_t slot) const noexcept;

  [[nodiscard]] std::uint32_t claim_idle_core_in(SlotSpan span, bool fast_only) noexcept;
  [[nodiscard]] std::uint32_t claim_idle_cpu_in(SlotSpan span, bool fast_only) noexcept;

  [[nodiscard]] SlotSpan whole_node() const noexcept { return {0, m_cpu_count}; }

  [[nodiscard]] bool is_fast(const std::uint32_t slot) const noexcept {
    return m_slots[slot].capacity == m_top_capacity.load(std::memory_order_relaxed);
  }

  // Calls `fn(index)` for the bits set in a range of bitmap until it returns true, which it then
  // returns as well.
  template <typename Fn>
  static bool for_each_bit(const klib::BmiWord* bitmap, const std::uint32_t first,
                           const std::uint32_t end, Fn&& fn) noexcept {
    if (first >= end) {
      return false;
    }

    for (std::uint32_t word = word_of(first); word * BITS_PER_WORD < end; ++word) {
      const std::uint32_t base = word * BITS_PER_WORD;
      std::uint64_t bits = bitmap[word].snapshot();

      if (first > base) {
        bits &= ~std::uint64_t{0} << (first - base);
      }

      if (end - base < BITS_PER_WORD) {
        bits &= (std::uint64_t{1} << (end - base)) - 1;
      }

      for (; bits != 0; bits &= bits - 1) {
        if (fn(base + static_cast<std::uint32_t>(std::countr_zero(bits)))) {
          return true;
        }
      }
    }

    return false;
  }

 public:
  static constexpr std::uint32_t NO_CPU = ~0u;

  constexpr NumaDomain() noexcept = default;

  NumaDomain(const NumaDomain&) = delete;
  NumaDomain& operator=(const NumaDomain&) = delete;

  [[nodiscard]] auto initialize(std::uint32_t node_id, std::span<const CpuPlacement> cpus,
                                std::span<const std::uint32_t> neighbors) noexcept
      -> std::expected<void, Error>;

  void release() noexcept;

  [[nodiscard]] std::uint32_t node_id() const noexcept { return m_node_id; }

  [[nodiscard]] bool has_idle_cpus() const noexcept {
    for (std::uint32_t word = 0; word < m_words; ++word) {
      if (m_idle_cpus[word].snapshot() != 0) {
        return true;
      }
    }

    return false;
  }

  [[nodiscard]] std::uint32_t cpu_count() const noexcept { return m_cpu_count; }
  [[nodiscard]] std::uint32_t core_count() const noexcept { return m_core_count; }
  [[nodiscard]] std::uint32_t cpu_at(const std::uint32_t slot) const noexcept {
    return m_slots[slot].cpu;
  }

  [[nodiscard]] SlotSpan group_of(const std::uint32_t slot, const Sharing level) const noexcept {
    return m_slots[slot].groups[static_cast<std::uint32_t>(level)];
  }

  [[nodiscard]] std::uint32_t capacity_of(const std::uint32_t slot) const noexcept {
    return m_slots[slot].capacity;
  }

  void set_capacity(std::uint32_t slot, std::uint32_t capacity) noexcept;
  [[nodiscard]] std::span<const std::uint32_t> neighbors() const noexcept {
    return {m_neighbors, m_neighbor_count};
  }

  void mark_idle(std::uint32_t slot) const noexcept;
  void mark_busy(const std::uint32_t slot) noexcept { (void)claim_cpu(slot); }
  [[nodiscard]] bool claim_cpu(std::uint32_t slot) noexcept;
  [[nodiscard]] std::uint32_t claim_idle_core() noexcept;
  [[nodiscard]] std::uint32_t claim_idle_cpu() noexcept;
  [[nodiscard]] std::uint32_t claim_near(std::uint32_t slot) noexcept;
  [[nodiscard]] std::uint32_t idle_cpu_count() const noexcept;
  void set_overloaded(std::uint32_t slot, bool overloaded) const noexcept;

  template <typename Fn>
  void for_each_overloaded(const std::uint32_t start_slot, Fn&& fn) const noexcept {
    for (std::uint32_t step = 0; step < m_words; ++step) {
      const std::uint32_t word = (word_of(start_slot) + step) % m_words;

      for (std::uint64_t bits = m_overloaded[word].snapshot(); bits != 0; bits &= bits - 1) {
        const auto bit = static_cast<std::uint32_t>(std::countr_zero(bits));
        if (fn(cpu_at(word * BITS_PER_WORD + bit))) {
          return;
        }
      }
    }
  }

  template <typename Fn>
  void for_each_overloaded_near(const std::uint32_t slot, Fn&& fn) const noexcept {
    SlotSpan seen{.first = slot, .count = 1};

    const auto visit = [&](const std::uint32_t candidate) {
      return !seen.contains(candidate) && fn(cpu_at(candidate));
    };

    const auto look_in = [&](const SlotSpan span) {
      const std::uint32_t end = span.first + span.count;
      return for_each_bit(m_overloaded, slot, end, visit) ||
             for_each_bit(m_overloaded, span.first, slot, visit);
    };

    for (const SlotSpan group : m_slots[slot].groups) {
      if (group != seen) {
        if (look_in(group)) {
          return;
        }

        seen = group;
      }
    }

    (void)look_in(whole_node());
  }
};
}  // namespace kernel::sched
