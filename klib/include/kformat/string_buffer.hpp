#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <string_view>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
class WriteTracker {
  std::size_t m_capacity;
  std::size_t m_total_written{0};

 public:
  constexpr explicit WriteTracker(const std::size_t max_capacity) noexcept
      : m_capacity(max_capacity) {}

  [[nodiscard]] constexpr std::size_t writable_capacity() const noexcept {
    return m_capacity > 0 ? m_capacity - 1 : 0;
  }

  [[nodiscard]] constexpr std::size_t current_offset() const noexcept {
    return std::min(m_total_written, writable_capacity());
  }

  [[nodiscard]] constexpr std::size_t available_space() const noexcept {
    return writable_capacity() - current_offset();
  }

  constexpr void record_write(const std::size_t n) noexcept { m_total_written += n; }

  [[nodiscard]] constexpr std::size_t total_written() const noexcept { return m_total_written; }
};

class StringBuffer {
  std::span<char> m_buffer;
  WriteTracker m_tracker;

 public:
  constexpr explicit StringBuffer(const std::span<char> buffer) noexcept
      : m_buffer(buffer), m_tracker(buffer.size()) {}

  constexpr StringBuffer(char* buf, const std::size_t max_size) noexcept
      : m_buffer(buf, max_size), m_tracker(max_size) {}

  [[gnu::always_inline]] constexpr void push(const char c) noexcept {
    if (m_tracker.available_space() > 0) {
      m_buffer[m_tracker.current_offset()] = c;
    }

    m_tracker.record_write(1);
  }

  constexpr void append(const std::string_view sv) noexcept {
    const std::size_t copy_len = std::min(sv.length(), m_tracker.available_space());
    if (copy_len > 0) {
      std::ranges::copy_n(sv.begin(), copy_len, m_buffer.begin() + m_tracker.current_offset());
    }

    m_tracker.record_write(sv.length());
  }

  constexpr void append_fill(const std::size_t count, const char c) noexcept {
    const std::size_t fill_len = std::min(count, m_tracker.available_space());
    if (fill_len > 0) {
      std::ranges::fill_n(m_buffer.begin() + m_tracker.current_offset(), fill_len, c);
    }

    m_tracker.record_write(count);
  }

  constexpr std::size_t finish() noexcept {
    if (!m_buffer.empty()) {
      m_buffer[m_tracker.current_offset()] = '\0';
    }

    return m_tracker.total_written();
  }

  constexpr std::span<char> advance(const std::size_t n) noexcept {
    if (n > m_tracker.available_space()) {
      return {};
    }

    const std::span<char> block = m_buffer.subspan(m_tracker.current_offset(), n);
    m_tracker.record_write(n);
    return block;
  }

  [[nodiscard]] constexpr std::span<char> active_span() noexcept {
    return m_buffer.first(m_tracker.current_offset());
  }

  [[nodiscard]] constexpr std::span<const char> active_span() const noexcept {
    return m_buffer.first(m_tracker.current_offset());
  }

  [[nodiscard]] constexpr std::string_view view() const noexcept {
    return {m_buffer.data(), m_tracker.current_offset()};
  }
};
}  // namespace KLIB_NAMESPACE
