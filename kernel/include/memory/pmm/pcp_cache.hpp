#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <new>

#include "page.hpp"

namespace kernel::memory::pmm {
inline constexpr std::uint8_t PCP_MAX_ORDER = 3;

class PcpList {
  std::uint16_t m_head{0};
  std::uint16_t m_tail{0};
  std::uint16_t m_count{0};

  std::uint16_t m_high{0};
  std::uint16_t m_batch{0};

  static constexpr std::uint16_t MAX_CAPACITY = 256;
  static constexpr std::uint16_t MASK = MAX_CAPACITY - 1;

  Page* m_pages[MAX_CAPACITY]{};

 public:
  void tune(const std::uint64_t zone_free_pages, const std::uint8_t order) noexcept {
    const std::uint16_t base_high = MAX_CAPACITY >> order;
    const std::uint16_t base_batch = 32 >> order;

    std::uint16_t divisor = 1;
    if (zone_free_pages < 1024) {
      divisor = 4;
    } else if (zone_free_pages < 8192) {
      divisor = 2;
    }

    m_high = std::clamp<std::uint16_t>(base_high / divisor, 1, MAX_CAPACITY);
    m_batch = std::clamp<std::uint16_t>(base_batch / divisor, 1, m_high);
  }

  [[nodiscard]] constexpr std::uint16_t size() const noexcept { return m_count; }
  [[nodiscard]] constexpr bool empty() const noexcept { return m_count == 0; }
  [[nodiscard]] constexpr bool needs_drain() const noexcept { return m_count >= m_high; }
  [[nodiscard]] constexpr std::uint16_t batch_size() const noexcept { return m_batch; }

  // Requires: the list has room, i.e. the caller drained it once needs_drain() became true.
  [[gnu::always_inline]] void push_hot(Page* p) noexcept {
    m_pages[m_tail] = p;
    m_tail = (m_tail + 1) & MASK;
    m_count++;
  }

  [[nodiscard, gnu::always_inline]] Page* pop_hot() noexcept {
    if (m_count == 0) [[unlikely]] {
      return nullptr;
    }

    m_tail = (m_tail - 1) & MASK;
    m_count--;
    return m_pages[m_tail];
  }

  [[nodiscard, gnu::always_inline]] Page* pop_cold() noexcept {
    if (m_count == 0) [[unlikely]] {
      return nullptr;
    }

    Page* p = m_pages[m_head];
    m_head = (m_head + 1) & MASK;
    m_count--;
    return p;
  }
};

struct alignas(std::hardware_destructive_interference_size) PcpCache {
  std::array<PcpList, PCP_MAX_ORDER + 1> lists;
};
}  // namespace kernel::memory::pmm
