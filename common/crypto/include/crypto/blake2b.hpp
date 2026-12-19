#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "crypto/bytes.hpp"
#include "internal/compiler.h"

namespace KLIB_NAMESPACE::crypto {
class Blake2b {
 public:
  static constexpr std::size_t BLOCK_BYTES = 128;
  static constexpr std::size_t MAX_DIGEST_BYTES = 64;
  static constexpr std::size_t MAX_KEY_BYTES = 64;

 private:
  static constexpr std::array<std::uint64_t, 8> IV = {
      0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
      0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179,
  };

  void compress(std::span<const std::byte, BLOCK_BYTES> block, bool last) noexcept;
  void wipe() noexcept;

  std::array<std::uint64_t, 8> m_h{};
  __uint128_t m_total{0};
  std::array<std::byte, BLOCK_BYTES> m_buf{};
  std::uint32_t m_buf_len{0};
  std::uint32_t m_digest_bytes{MAX_DIGEST_BYTES};

 public:
  constexpr explicit Blake2b(std::size_t digest_bytes = MAX_DIGEST_BYTES,
                             std::span<const std::byte> key = {}) noexcept {
    digest_bytes = std::clamp<std::size_t>(digest_bytes, 1, MAX_DIGEST_BYTES);
    const std::size_t key_bytes = std::min(key.size(), MAX_KEY_BYTES);

    m_h = IV;
    m_h[0] ^= 0x0101'0000ul ^ (key_bytes << 8) ^ digest_bytes;
    m_digest_bytes = static_cast<std::uint32_t>(digest_bytes);

    if (key_bytes != 0) {
      if consteval {
        for (std::size_t i = 0; i < key_bytes; ++i) {
          m_buf[i] = key[i];
        }
      } else {
        std::memcpy(m_buf.data(), key.data(), key_bytes);
      }

      m_buf_len = BLOCK_BYTES;
    }
  }

  Blake2b(const Blake2b&) noexcept = default;
  Blake2b& operator=(const Blake2b& other) noexcept;

  Blake2b(Blake2b&& other) noexcept;
  Blake2b& operator=(Blake2b&& other) noexcept;

  ~Blake2b() noexcept { wipe(); }

  void finalize(std::span<std::byte> out) noexcept;
  void update(std::span<const std::byte> data) noexcept;

  [[nodiscard]] std::size_t digest_bytes() const noexcept { return m_digest_bytes; }

  static void hash(std::span<std::byte> out, std::span<const std::byte> in,
                   std::span<const std::byte> key = {}) noexcept;

  template <std::size_t DigestBytes = MAX_DIGEST_BYTES>
    requires(DigestBytes >= 1 && DigestBytes <= MAX_DIGEST_BYTES)
  [[nodiscard]] static std::array<std::byte, DigestBytes> hash(
      std::span<const std::byte> in, std::span<const std::byte> key = {}) noexcept {
    std::array<std::byte, DigestBytes> out{};
    hash(out, in, key);
    return out;
  }
};
}  // namespace KLIB_NAMESPACE::crypto