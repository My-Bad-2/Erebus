module;

#include <macros/compiler.h>

export module erebus.entropy:bitstream;

import std;
import erebus.base;

export namespace KLIB_NAMESPACE::entropy::bitstream {
// MSB-aligned 64-bit reverse bit reader for RFC 8878 backward bitstreams.
// Valid unread bits sit at [64 - m_bits_in_buf, 63]; all lower bits are strictly 0 so
// peek_bits_padded(n) is a branchless right shift with automatic zero padding.
class ReverseBitReader {
 public:
  [[nodiscard]] bool init(std::span<const std::byte> src) noexcept {
    if (src.empty()) {
      return false;
    }

    std::uint8_t last = std::to_integer<std::uint8_t>(src.back());
    if (last == 0) {
      return false;
    }

    std::uint8_t padding = static_cast<std::uint8_t>(std::countl_zero(last)) + 1u;
    m_base = src.data();
    m_ptr = src.data() + src.size() - 1;
    m_bits_in_buf = static_cast<std::uint8_t>(8u - padding);
    m_buf = (m_bits_in_buf > 0) ? (static_cast<std::uint64_t>(last) << (64u - m_bits_in_buf)) : 0;
    refill_fast();
    return true;
  }

  // Hands off a fast-loop 8-byte window [win_ptr, win_ptr + 8) where the top bits_consumed bits
  // were already read. Preserves the exact bits_left() invariant with zero UB shifts.
  void init_from_window(const std::byte* base, const std::byte* win_ptr,
                        std::uint8_t bits_consumed) noexcept {
    m_base = base;
    m_ptr = win_ptr;
    if (bits_consumed >= 64u) {
      m_buf = 0;
      m_bits_in_buf = 0;
    } else {
      std::uint64_t v =
          KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{win_ptr, 8});
      m_buf = v << bits_consumed;
      m_bits_in_buf = static_cast<std::uint8_t>(64u - bits_consumed);
    }

    refill_fast();
  }

  [[nodiscard]] std::size_t bits_left() const noexcept {
    return m_bits_in_buf + static_cast<std::size_t>(m_ptr - m_base) * 8u;
  }

  [[nodiscard]] std::uint8_t bits_in_buf() const noexcept { return m_bits_in_buf; }

  [[nodiscard]] std::uint64_t raw_buf() const noexcept { return m_buf; }

  void refill_fast() noexcept {
    if (m_bits_in_buf > 56 || m_ptr == m_base) {
      return;
    }

    std::size_t avail_bytes = static_cast<std::size_t>(m_ptr - m_base);
    if (m_bits_in_buf == 0 && avail_bytes >= 8) {
      m_ptr -= 8;
      m_buf = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{m_ptr, 8});
      m_bits_in_buf = 64;
      return;
    }

    std::size_t free_bytes = (64u - m_bits_in_buf) >> 3;
    if (avail_bytes >= 8) {
      // One unaligned load avoids a byte loop on every refill; drop unused bottom bytes first so
      // bits below m_bits_in_buf remain strictly zero.
      std::uint64_t v =
          KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{m_ptr - 8, 8});
      std::uint8_t drop_bits = static_cast<std::uint8_t>(64u - free_bytes * 8u);
      v >>= drop_bits;
      std::uint8_t shift = static_cast<std::uint8_t>((64u - m_bits_in_buf) - free_bytes * 8u);
      m_buf |= (v << shift);
      m_ptr -= free_bytes;
      m_bits_in_buf = static_cast<std::uint8_t>(m_bits_in_buf + free_bytes * 8u);
      return;
    }

    std::size_t take = std::min(free_bytes, avail_bytes);
    std::uint64_t chunk = 0;
    for (std::size_t i = 0; i < take; ++i) {
      --m_ptr;
      chunk = (chunk << 8) | std::to_integer<std::uint8_t>(*m_ptr);
    }

    std::uint8_t shift = static_cast<std::uint8_t>((64u - m_bits_in_buf) - take * 8u);
    m_buf |= (chunk << shift);
    m_bits_in_buf = static_cast<std::uint8_t>(m_bits_in_buf + take * 8u);
  }

  [[nodiscard]] bool read_bits(std::uint8_t n, std::uint32_t& out) noexcept {
    if (n == 0) {
      out = 0;
      return true;
    }

    if (n > 32 || n > bits_left()) {
      return false;
    }

    if (m_bits_in_buf < n) {
      refill_fast();
    }

    out = static_cast<std::uint32_t>(m_buf >> (64u - n));
    m_buf <<= n;
    m_bits_in_buf = static_cast<std::uint8_t>(m_bits_in_buf - n);
    if (m_bits_in_buf < 32 && m_ptr > m_base) {
      refill_fast();
    }

    return true;
  }

  [[nodiscard]] std::uint32_t peek_bits_padded(std::uint8_t n) const noexcept {
    if (n == 0) {
      return 0;
    }

    return static_cast<std::uint32_t>(m_buf >> (64u - n));
  }

  [[nodiscard]] bool consume_bits(std::uint8_t n) noexcept {
    if (n == 0) {
      return true;
    }

    if (n > m_bits_in_buf) {
      return false;
    }

    m_buf <<= n;
    m_bits_in_buf = static_cast<std::uint8_t>(m_bits_in_buf - n);
    if (m_bits_in_buf < 32 && m_ptr > m_base) {
      refill_fast();
    }

    return true;
  }

  void consume_unchecked(std::uint8_t n) noexcept {
    if (n == 0) {
      return;
    }

    m_buf <<= n;
    m_bits_in_buf = static_cast<std::uint8_t>(m_bits_in_buf - n);
  }

 private:
  const std::byte* m_base = nullptr;
  const std::byte* m_ptr = nullptr;
  std::uint64_t m_buf = 0;
  std::uint8_t m_bits_in_buf = 0;
};

// 64-bit LSB-first bit writer for RFC 8878 backward streams and forward FSE NCount headers.
class ForwardBitWriter {
 public:
  explicit ForwardBitWriter(std::span<std::byte> dst) noexcept : m_dst(dst) {}

  [[nodiscard]] bool write_bits(std::uint32_t val, std::uint8_t n) noexcept {
    if (n == 0) {
      return true;
    }

    if (n > 32) {
      return false;
    }

    if (n < 32) {
      val &= (1u << n) - 1u;
    }

    m_acc |= static_cast<std::uint64_t>(val) << m_bit_count;
    m_bit_count = static_cast<std::uint8_t>(m_bit_count + n);

    if (m_bit_count >= 32 && m_pos + 4 <= m_dst.size()) {
      KLIB_NAMESPACE::endian::store_le32(m_dst.subspan(m_pos).first<4>(),
                                         static_cast<std::uint32_t>(m_acc));
      m_acc >>= 32;
      m_bit_count = static_cast<std::uint8_t>(m_bit_count - 32);
      m_pos += 4;
    }

    while (m_bit_count >= 8) {
      if (m_pos >= m_dst.size()) {
        return false;
      }

      m_dst[m_pos++] = static_cast<std::byte>(m_acc & 0xFFu);
      m_acc >>= 8;
      m_bit_count = static_cast<std::uint8_t>(m_bit_count - 8);
    }

    return true;
  }

  // Appends the RFC 8878 terminating sentinel '1' bit and byte-aligns.
  [[nodiscard]] std::optional<std::size_t> finish_with_sentinel() noexcept {
    if (!write_bits(1u, 1)) {
      return std::nullopt;
    }

    return finish_zero_padded();
  }

  // Byte-aligns with zero padding bits (no sentinel), used for FSE NCount headers.
  [[nodiscard]] std::optional<std::size_t> finish_zero_padded() noexcept {
    if (m_bit_count > 0) {
      if (m_pos >= m_dst.size()) {
        return std::nullopt;
      }

      m_dst[m_pos++] = static_cast<std::byte>(m_acc & 0xFFu);
      m_acc = 0;
      m_bit_count = 0;
    }

    return m_pos;
  }

 private:
  std::span<std::byte> m_dst;
  std::size_t m_pos = 0;
  std::uint64_t m_acc = 0;
  std::uint8_t m_bit_count = 0;
};

// Hardened little-endian forward bit reader for RFC 8878 FSE NCount headers.
class ForwardBitReader {
 public:
  explicit ForwardBitReader(std::span<const std::byte> src) noexcept
      : m_src(src), m_total_bits(src.size() * 8u) {}

  [[nodiscard]] std::size_t bits_left() const noexcept { return m_total_bits - m_bit_pos; }

  [[nodiscard]] std::size_t bytes_consumed() const noexcept { return (m_bit_pos + 7u) >> 3; }

  [[nodiscard]] std::uint32_t peek_bits(std::uint8_t n) const noexcept {
    if (n == 0 || n > 32) {
      return 0;
    }

    std::size_t byte_idx = m_bit_pos >> 3;
    if (byte_idx >= m_src.size()) {
      return 0;
    }

    std::size_t bit_off = m_bit_pos & 7u;
    std::uint64_t val = 0;
    std::size_t avail = std::min<std::size_t>(8, m_src.size() - byte_idx);
    if (avail == 8) {
      val = KLIB_NAMESPACE::endian::load_le64(
          std::span<const std::byte, 8>{m_src.data() + byte_idx, 8});
    } else {
      for (std::size_t i = 0; i < avail; ++i) {
        val |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(m_src[byte_idx + i]))
               << (i * 8u);
      }
    }

    std::uint64_t shifted = val >> bit_off;
    if (n == 32) {
      return static_cast<std::uint32_t>(shifted);
    }

    return static_cast<std::uint32_t>(shifted & ((std::uint64_t{1} << n) - 1u));
  }

  [[nodiscard]] bool consume_bits(std::uint8_t n) noexcept {
    if (n > bits_left()) {
      return false;
    }

    m_bit_pos += n;
    return true;
  }

  [[nodiscard]] bool read_bits(std::uint8_t n, std::uint32_t& out) noexcept {
    if (n > 32 || n > bits_left()) {
      return false;
    }

    out = peek_bits(n);
    m_bit_pos += n;
    return true;
  }

 private:
  std::span<const std::byte> m_src;
  std::size_t m_total_bits = 0;
  std::size_t m_bit_pos = 0;
};
}  // namespace KLIB_NAMESPACE::entropy::bitstream
