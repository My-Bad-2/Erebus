#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <string_view>

#include "internal/compiler.h"
#include "string.h"

namespace KLIB_NAMESPACE {
class WriteTracker {
  std::size_t m_writable_capacity;
  std::size_t m_total_written{0};

 public:
  constexpr explicit WriteTracker(const std::size_t max_capacity) noexcept
      : m_writable_capacity(max_capacity > 0 ? max_capacity - 1 : 0) {}

  [[nodiscard]] constexpr std::size_t writable_capacity() const noexcept {
    return m_writable_capacity;
  }

  [[nodiscard]] constexpr std::size_t current_offset() const noexcept {
    return m_total_written < m_writable_capacity ? m_total_written : m_writable_capacity;
  }

  [[nodiscard]] constexpr std::size_t available_space() const noexcept {
    return m_total_written < m_writable_capacity ? m_writable_capacity - m_total_written : 0;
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
    const std::size_t pos = m_tracker.total_written();
    if (pos < m_tracker.writable_capacity()) [[likely]] {
      m_buffer[pos] = c;
    }

    m_tracker.record_write(1);
  }

  constexpr void append(const std::string_view sv) noexcept {
    const std::size_t avail = m_tracker.available_space();
    const std::size_t copy_len = sv.length() < avail ? sv.length() : avail;
    if (copy_len > 0) [[likely]] {
      char* const dst = m_buffer.data() + m_tracker.current_offset();
      if !consteval {
        KLIB_NAMESPACE::memcpy(dst, sv.data(), copy_len);
      } else {
        std::ranges::copy_n(sv.begin(), copy_len, dst);
      }
    }

    m_tracker.record_write(sv.length());
  }

  constexpr void append_fill(const std::size_t count, const char c) noexcept {
    const std::size_t avail = m_tracker.available_space();
    const std::size_t fill_len = count < avail ? count : avail;
    if (fill_len > 0) [[likely]] {
      char* const dst = m_buffer.data() + m_tracker.current_offset();
      if !consteval {
        KLIB_NAMESPACE::memset(dst, static_cast<unsigned char>(c), fill_len);
      } else {
        std::ranges::fill_n(dst, fill_len, c);
      }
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
