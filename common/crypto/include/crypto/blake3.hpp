#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "crypto/bytes.hpp"
#include "internal/compiler.h"

namespace KLIB_NAMESPACE::crypto {
class Blake3 {
 public:
  static constexpr std::size_t BLOCK_BYTES = 64;
  static constexpr std::size_t CHUNK_BYTES = 1024;
  static constexpr std::size_t KEY_BYTES = 32;
  static constexpr std::size_t OUT_BYTES = 32;
  static constexpr std::size_t MAX_DEPTH = 54;

  using Key = std::array<std::byte, KEY_BYTES>;
  using KeyView = std::span<const std::byte, KEY_BYTES>;
  using Digest = std::array<std::byte, OUT_BYTES>;

 private:
  using Cv = std::array<std::uint32_t, 8>;

  static constexpr Cv IV = {
      0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
      0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
  };

  struct ChunkState {
    Cv cv{};
    std::uint64_t chunk_counter{0};
    std::array<std::byte, BLOCK_BYTES> buf{};
    std::uint8_t buf_len{0};
    std::uint8_t blocks_compressed{0};
    std::uint8_t flags{0};

    [[nodiscard]] constexpr std::size_t len() const noexcept {
      return static_cast<std::size_t>(blocks_compressed) * BLOCK_BYTES + buf_len;
    }

    constexpr void reset(const Cv& key_words, std::uint64_t counter,
                         std::uint8_t domain_flags) noexcept {
      cv = key_words;
      chunk_counter = counter;
      buf_len = 0;
      blocks_compressed = 0;
      flags = domain_flags;
    }
  };

  constexpr Blake3(const Cv& key_words, std::uint8_t domain_flags) noexcept
      : m_key{key_words}, m_flags{domain_flags} {
    m_chunk.reset(key_words, 0, domain_flags);
  }

  void add_chunk_cv(Cv new_cv, std::uint64_t total_chunks) noexcept;
  void push_cv(const Cv& cv) noexcept;
  [[nodiscard]] Cv pop_cv() noexcept;
  void wipe() noexcept;

  ChunkState m_chunk{};
  Cv m_key{IV};
  std::array<Cv, MAX_DEPTH> m_cv_stack{};
  std::uint8_t m_cv_stack_len{0};
  std::uint8_t m_flags{0};

 public:
  constexpr Blake3() noexcept : Blake3{IV, 0} {}

  [[nodiscard]] static Blake3 keyed(KeyView key) noexcept;
  [[nodiscard]] static Blake3 derive_key(std::string_view context) noexcept;

  Blake3(const Blake3&) noexcept = default;
  Blake3& operator=(const Blake3& other) noexcept;

  Blake3(Blake3&& other) noexcept;
  Blake3& operator=(Blake3&& other) noexcept;

  ~Blake3() noexcept { wipe(); }

  void update(std::span<const std::byte> data) noexcept;
  void finalize(std::span<std::byte> out) noexcept { finalize_seek(0, out); }
  void finalize_seek(std::uint64_t seek, std::span<std::byte> out) noexcept;

  static void hash(std::span<std::byte> out, std::span<const std::byte> in) noexcept;
  static void hash_keyed(std::span<std::byte> out, std::span<const std::byte> in,
                         KeyView key) noexcept;
  static void hash_derive_key(std::span<std::byte> out, std::string_view context,
                              std::span<const std::byte> material) noexcept;

  template <std::size_t DigestBytes = OUT_BYTES>
    requires(DigestBytes >= 1)
  [[nodiscard]] static std::array<std::byte, DigestBytes> hash(
      std::span<const std::byte> in) noexcept {
    std::array<std::byte, DigestBytes> out{};
    hash(out, in);
    return out;
  }

  template <std::size_t DigestBytes = OUT_BYTES>
    requires(DigestBytes >= 1)
  [[nodiscard]] static std::array<std::byte, DigestBytes> hash_keyed(std::span<const std::byte> in,
                                                                     KeyView key) noexcept {
    std::array<std::byte, DigestBytes> out{};
    hash_keyed(out, in, key);
    return out;
  }

  template <std::size_t DigestBytes = OUT_BYTES>
    requires(DigestBytes >= 1)
  [[nodiscard]] static std::array<std::byte, DigestBytes> hash_derive_key(
      std::string_view context, std::span<const std::byte> material) noexcept {
    std::array<std::byte, DigestBytes> out{};
    hash_derive_key(out, context, material);
    return out;
  }
};
}  // namespace KLIB_NAMESPACE::crypto
