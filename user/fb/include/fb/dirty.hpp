#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "fb/backend.hpp"

namespace user::fb {
template <std::size_t Capacity = 16>
class DirtyRegion {
  std::array<Rect, Capacity> m_rects{};
  std::size_t m_count{0};

 public:
  static constexpr std::uint64_t MERGE_SLACK_PX = 2048;

  constexpr void clear() noexcept { m_count = 0; }
  [[nodiscard]] constexpr bool empty() const noexcept { return m_count == 0; }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return m_count; }
  [[nodiscard]] constexpr std::span<const Rect> rects() const noexcept {
    return {m_rects.data(), m_count};
  }

  constexpr void add(Rect incoming, std::uint32_t max_w, std::uint32_t max_h) noexcept {
    incoming = incoming.clip(max_w, max_h);
    if (incoming.empty()) {
      return;
    }

    for (std::size_t i = 0; i < m_count;) {
      if (m_rects[i].contains(incoming)) {
        return;
      }

      if (incoming.contains(m_rects[i])) {
        m_rects[i] = m_rects[--m_count];
        continue;
      }

      const Rect joined = m_rects[i].unite(incoming);
      if (joined.area() <= m_rects[i].area() + incoming.area() + MERGE_SLACK_PX) {
        incoming = joined;
        m_rects[i] = m_rects[--m_count];
        i = 0;
        continue;
      }

      ++i;
    }

    if (m_count < Capacity) {
      m_rects[m_count++] = incoming;
      return;
    }

    std::size_t best_idx = 0;
    std::uint64_t best_waste = ~0ul;
    for (std::size_t i = 0; i < m_count; ++i) {
      const std::uint64_t waste = m_rects[i].unite(incoming).area() - m_rects[i].area();
      if (waste < best_waste) {
        best_waste = waste;
        best_idx = i;
      }
    }

    m_rects[best_idx] = m_rects[best_idx].unite(incoming);
  }

  constexpr void mark_full(std::uint32_t max_w, std::uint32_t max_h) noexcept {
    m_count = 0;
    if (max_w > 0 && max_h > 0) {
      m_rects[m_count++] = {.x = 0, .y = 0, .w = max_w, .h = max_h};
    }
  }
};
}  // namespace user::fb