module;

#include <macros/compiler.h>

export module erebus.crypto:aes_gcm_siv;

import std;

export namespace KLIB_NAMESPACE::crypto {
// RFC 8452 nonce-misuse-resistant AEAD. On auth failure, open_in_place() zeroes `data`.
namespace aes128_gcm_siv {
inline constexpr std::size_t KEY_BYTES = 16;
inline constexpr std::size_t NONCE_BYTES = 12;
inline constexpr std::size_t TAG_BYTES = 16;

using Key = std::array<std::byte, KEY_BYTES>;
using Nonce = std::array<std::byte, NONCE_BYTES>;
using Tag = std::array<std::byte, TAG_BYTES>;
using KeyView = std::span<const std::byte, KEY_BYTES>;
using NonceView = std::span<const std::byte, NONCE_BYTES>;
using TagView = std::span<const std::byte, TAG_BYTES>;

void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept;

[[nodiscard]] bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                              std::span<const std::byte> ciphertext, TagView tag) noexcept;

[[nodiscard]] bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                                 std::span<std::byte> data, TagView tag) noexcept;
}  // namespace aes128_gcm_siv

namespace aes256_gcm_siv {
inline constexpr std::size_t KEY_BYTES = 32;
inline constexpr std::size_t NONCE_BYTES = 12;
inline constexpr std::size_t TAG_BYTES = 16;

using Key = std::array<std::byte, KEY_BYTES>;
using Nonce = std::array<std::byte, NONCE_BYTES>;
using Tag = std::array<std::byte, TAG_BYTES>;
using KeyView = std::span<const std::byte, KEY_BYTES>;
using NonceView = std::span<const std::byte, NONCE_BYTES>;
using TagView = std::span<const std::byte, TAG_BYTES>;

void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept;

[[nodiscard]] bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                              std::span<const std::byte> ciphertext, TagView tag) noexcept;

[[nodiscard]] bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                                 std::span<std::byte> data, TagView tag) noexcept;
}  // namespace aes256_gcm_siv
}  // namespace KLIB_NAMESPACE::crypto
