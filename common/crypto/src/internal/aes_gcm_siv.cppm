module;

#include <macros/compiler.h>

module erebus.crypto:internal_aes_gcm_siv;

import std;

namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv {
inline constexpr std::size_t kNonceBytes = 12;
inline constexpr std::size_t kTagBytes = 16;

template <std::size_t KeyBytes>
inline constexpr std::size_t kAesRounds = (KeyBytes == 16) ? 10 : 14;

template <std::size_t KeyBytes>
inline constexpr std::size_t kAesRoundKeys = kAesRounds<KeyBytes> + 1;

namespace scalar {
template <std::size_t KeyBytes>
void seal(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
          std::span<const std::byte> aad, std::span<std::byte> data,
          std::span<std::byte, kTagBytes> tag_out) noexcept;

template <std::size_t KeyBytes>
bool verify_tag(std::span<const std::byte, KeyBytes> key,
                std::span<const std::byte, kNonceBytes> nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext,
                std::span<const std::byte, kTagBytes> tag) noexcept;

template <std::size_t KeyBytes>
bool open(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
          std::span<const std::byte> aad, std::span<std::byte> data,
          std::span<const std::byte, kTagBytes> tag) noexcept;
}  // namespace scalar

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace aesni {
template <std::size_t KeyBytes>
void seal(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
          std::span<const std::byte> aad, std::span<std::byte> data,
          std::span<std::byte, kTagBytes> tag_out) noexcept;

template <std::size_t KeyBytes>
bool verify_tag(std::span<const std::byte, KeyBytes> key,
                std::span<const std::byte, kNonceBytes> nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext,
                std::span<const std::byte, kTagBytes> tag) noexcept;

template <std::size_t KeyBytes>
bool open(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
          std::span<const std::byte> aad, std::span<std::byte> data,
          std::span<const std::byte, kTagBytes> tag) noexcept;
}  // namespace aesni

namespace vaes {
template <std::size_t KeyBytes>
void seal(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
          std::span<const std::byte> aad, std::span<std::byte> data,
          std::span<std::byte, kTagBytes> tag_out) noexcept;

template <std::size_t KeyBytes>
bool verify_tag(std::span<const std::byte, KeyBytes> key,
                std::span<const std::byte, kNonceBytes> nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext,
                std::span<const std::byte, kTagBytes> tag) noexcept;

template <std::size_t KeyBytes>
bool open(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
          std::span<const std::byte> aad, std::span<std::byte> data,
          std::span<const std::byte, kTagBytes> tag) noexcept;
}  // namespace vaes
#endif
}  // namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv
