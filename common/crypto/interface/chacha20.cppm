module;

#include <macros/compiler.h>

export module erebus.crypto:chacha20;

import std;

export namespace KLIB_NAMESPACE::crypto {
namespace chacha20 {
inline constexpr std::size_t KEY_BYTES = 32;
inline constexpr std::size_t NONCE_BYTES = 12;
inline constexpr std::size_t BLOCK_BYTES = 64;
inline constexpr std::size_t HNONCE_BYTES = 16;

using Key = std::array<std::byte, KEY_BYTES>;
using Nonce = std::array<std::byte, NONCE_BYTES>;
using KeyView = std::span<const std::byte, KEY_BYTES>;
using NonceView = std::span<const std::byte, NONCE_BYTES>;
using HNonceView = std::span<const std::byte, HNONCE_BYTES>;

void block(KeyView key, std::uint32_t counter, NonceView nonce,
           std::span<std::byte, BLOCK_BYTES> out) noexcept;

void keystream(KeyView key, std::uint32_t counter, NonceView nonce,
               std::span<std::byte> out) noexcept;

void xor_stream(KeyView key, std::uint32_t counter, NonceView nonce,
                std::span<std::byte> data) noexcept;

void hchacha20(KeyView key, HNonceView nonce, std::span<std::byte, KEY_BYTES> out) noexcept;
}  // namespace chacha20

class ChaChaRng {
  static constexpr std::size_t BUFFER_BYTES = chacha20::BLOCK_BYTES - chacha20::KEY_BYTES;
  // Rekey at most every 1 MiB. Prevents 32-bit wraparound, and limits exposure per key.
  static constexpr std::size_t MAX_BYTES_PER_KEY = 1024 * 1024;

  chacha20::Key m_key{};
  std::array<std::byte, BUFFER_BYTES> m_buffer{};
  std::uint32_t m_available = 0;
  bool m_seeded = false;

  void take_buffered(std::span<std::byte>& out) noexcept;

 public:
  constexpr ChaChaRng() noexcept = default;
  explicit ChaChaRng(chacha20::KeyView seed) noexcept;

  ChaChaRng(const ChaChaRng&) = delete;
  ChaChaRng& operator=(const ChaChaRng&) = delete;

  ChaChaRng(ChaChaRng&& other) noexcept;
  ChaChaRng& operator=(ChaChaRng&& other) noexcept;

  ~ChaChaRng() noexcept { wipe(); }

  void reseed(chacha20::KeyView seed) noexcept;
  void fill(std::span<std::byte> out) noexcept;
  void wipe() noexcept;

  [[nodiscard]] bool seeded() const noexcept { return m_seeded; }
};
}  // namespace KLIB_NAMESPACE::crypto
