module;

#include <macros/compiler.h>

export module erebus.crypto:aead;

import std;
export import :chacha20;

export namespace KLIB_NAMESPACE::crypto {
namespace poly1305 {
inline constexpr std::size_t KEY_BYTES = 32;
inline constexpr std::size_t TAG_BYTES = 16;

using KeyView = std::span<const std::byte, KEY_BYTES>;
using Tag = std::array<std::byte, TAG_BYTES>;
using TagView = std::span<const std::byte, TAG_BYTES>;

class Mac {
  std::uint64_t m_r0{0};
  std::uint64_t m_r1{0};
  std::uint64_t m_r2{0};
  std::uint64_t m_h0{0};
  std::uint64_t m_h1{0};
  std::uint64_t m_h2{0};
  std::uint64_t m_pad0{0};
  std::uint64_t m_pad1{0};
  std::array<std::array<std::uint32_t, 5>, 4> m_rpow{};
  bool m_rpow_ready{false};
  std::array<std::byte, 16> m_buf{};
  std::size_t m_buf_len{0};

  void process_block(std::span<const std::byte, 16> block, bool is_final) noexcept;
  void ensure_rpow() noexcept;
  void process_4blocks_avx2(std::span<const std::byte> data) noexcept;

 public:
  explicit Mac(KeyView key) noexcept;
  ~Mac() noexcept { wipe(); }

  Mac(const Mac&) = delete;
  Mac& operator=(const Mac&) = delete;

  void update(std::span<const std::byte> data) noexcept;
  void update_zero_pad16(std::size_t unpadded_len) noexcept;
  void finalize(std::span<std::byte, TAG_BYTES> out) noexcept;
  void wipe() noexcept;
};
}  // namespace poly1305

namespace chacha20_poly1305 {
inline constexpr std::size_t KEY_BYTES = chacha20::KEY_BYTES;
inline constexpr std::size_t NONCE_BYTES = chacha20::NONCE_BYTES;
inline constexpr std::size_t TAG_BYTES = poly1305::TAG_BYTES;

using Key = chacha20::Key;
using Nonce = chacha20::Nonce;
using Tag = poly1305::Tag;
using KeyView = chacha20::KeyView;
using NonceView = chacha20::NonceView;
using TagView = poly1305::TagView;

// In-place or out-of-place encryption/authentication (RFC 8439).
// `data` is encrypted in place; 128-bit auth tag is written to `tag_out`.
void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept;

// Verifies `tag` in constant time without decrypting or modifying `data`.
[[nodiscard]] bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                              std::span<const std::byte> ciphertext, TagView tag) noexcept;

// Verifies `tag` in constant time BEFORE decrypting `data` in place.
// Returns false without modifying `data` on authentication failure.
[[nodiscard]] bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                                 std::span<std::byte> data, TagView tag) noexcept;
}  // namespace chacha20_poly1305

namespace xchacha20_poly1305 {
inline constexpr std::size_t KEY_BYTES = chacha20::KEY_BYTES;
inline constexpr std::size_t NONCE_BYTES = 24;
inline constexpr std::size_t TAG_BYTES = poly1305::TAG_BYTES;

using Key = chacha20::Key;
using Nonce = std::array<std::byte, NONCE_BYTES>;
using Tag = poly1305::Tag;
using KeyView = chacha20::KeyView;
using NonceView = std::span<const std::byte, NONCE_BYTES>;
using TagView = poly1305::TagView;

void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept;

[[nodiscard]] bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                              std::span<const std::byte> ciphertext, TagView tag) noexcept;

[[nodiscard]] bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                                 std::span<std::byte> data, TagView tag) noexcept;
}  // namespace xchacha20_poly1305
}  // namespace KLIB_NAMESPACE::crypto
