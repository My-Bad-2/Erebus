#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "crypto/bytes.hpp"
#include "internal/compiler.h"

namespace KLIB_NAMESPACE::crypto {
template <std::size_t C = 2, std::size_t D = 4>
  requires(C >= 1 && D >= 1)
class SipHash {
 public:
  static constexpr std::size_t KEY_BYTES = 16;
  static constexpr std::size_t BLOCK_BYTES = 8;
  static constexpr std::size_t DIGEST64_BYTES = 8;
  static constexpr std::size_t DIGEST128_BYTES = 16;
  static constexpr std::size_t COMPRESSION_ROUNDS = C;
  static constexpr std::size_t FINALIZATION_ROUNDS = D;

  using Key = std::array<std::byte, KEY_BYTES>;
  using KeyView = std::span<const std::byte, KEY_BYTES>;
  using Digest64 = std::array<std::byte, DIGEST64_BYTES>;
  using Digest128 = std::array<std::byte, DIGEST128_BYTES>;

  enum class OutputMode : std::uint8_t {
    Bits64 = 0,
    Bits128 = 1,
  };

 private:
  static constexpr std::array<std::uint64_t, 4> IV = {
      0x736f6d6570736575,
      0x646f72616e646f6d,
      0x6c7967656e657261,
      0x7465646279746573,
  };

  void compress_word(std::uint64_t m) noexcept;
  [[nodiscard]] std::uint64_t finish_final_block() noexcept;
  void wipe() noexcept;

  std::array<std::uint64_t, 4> m_v{};
  std::array<std::byte, BLOCK_BYTES> m_buf{};
  std::uint64_t m_total_len{0};
  std::uint8_t m_buf_len{0};
  OutputMode m_mode{OutputMode::Bits64};

 public:
  constexpr explicit SipHash(std::uint64_t k0, std::uint64_t k1,
                             OutputMode mode = OutputMode::Bits64) noexcept
      : m_v{
            IV[0] ^ k0,
            IV[1] ^ k1 ^ (mode == OutputMode::Bits128 ? 0xEE : 0),
            IV[2] ^ k0,
            IV[3] ^ k1,
        },
        m_mode{mode} {}

  constexpr explicit SipHash(KeyView key, OutputMode mode = OutputMode::Bits64) noexcept
      : SipHash{load_le64(key.template first<8>()), load_le64(key.template last<8>()), mode} {}

  SipHash(const SipHash&) noexcept = default;
  SipHash& operator=(const SipHash& other) noexcept;

  SipHash(SipHash&& other) noexcept;
  SipHash& operator=(SipHash&& other) noexcept;

  ~SipHash() noexcept { wipe(); }

  void update(std::span<const std::byte> data) noexcept;

  [[nodiscard]] std::uint64_t finalize64() noexcept;
  [[nodiscard]] Digest128 finalize128() noexcept;
  void finalize(std::span<std::byte> out) noexcept;

  [[nodiscard]] OutputMode mode() const noexcept { return m_mode; }
  [[nodiscard]] std::size_t digest_bytes() const noexcept {
    return m_mode == OutputMode::Bits128 ? DIGEST128_BYTES : DIGEST64_BYTES;
  }

  // Register-resident one-shot fast paths (bypass streaming buffer for short keys).
  [[nodiscard]] static std::uint64_t hash64(std::uint64_t k0, std::uint64_t k1,
                                            std::span<const std::byte> in) noexcept;

  [[nodiscard]] static std::uint64_t hash64(KeyView key, std::span<const std::byte> in) noexcept {
    return hash64(load_le64(key.template first<8>()), load_le64(key.template last<8>()), in);
  }

  [[nodiscard]] static Digest128 hash128(std::uint64_t k0, std::uint64_t k1,
                                         std::span<const std::byte> in) noexcept;

  [[nodiscard]] static Digest128 hash128(KeyView key, std::span<const std::byte> in) noexcept {
    return hash128(load_le64(key.template first<8>()), load_le64(key.template last<8>()), in);
  }

  static void hash(std::span<std::byte> out, std::span<const std::byte> in, KeyView key) noexcept;

  template <std::size_t DigestBytes = DIGEST64_BYTES>
    requires(DigestBytes == DIGEST64_BYTES || DigestBytes == DIGEST128_BYTES)
  [[nodiscard]] static std::array<std::byte, DigestBytes> hash(std::span<const std::byte> in,
                                                               KeyView key) noexcept {
    if constexpr (DigestBytes == DIGEST64_BYTES) {
      Digest64 out{};
      store_le64(out, hash64(key, in));
      return out;
    } else {
      return hash128(key, in);
    }
  }
};

using SipHash24 = SipHash<2, 4>;
using SipHash13 = SipHash<1, 3>;

extern template class SipHash<2, 4>;
extern template class SipHash<1, 3>;
}  // namespace KLIB_NAMESPACE::crypto
