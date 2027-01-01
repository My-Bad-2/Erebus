module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.simd;
import :internal_aes_gcm_siv;

namespace KLIB_NAMESPACE::crypto {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
namespace siv = detail::aes_gcm_siv;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
inline constexpr std::uint32_t kAesNiMask = simd::isa::bit(simd::isa::FeatureBit::Aes) |
                                            simd::isa::bit(simd::isa::FeatureBit::Pclmul) |
                                            simd::isa::bit(simd::isa::FeatureBit::Sse41);
inline constexpr std::uint32_t kVaesMask =
    kAesNiMask | simd::isa::bit(simd::isa::FeatureBit::Avx2) |
    simd::isa::bit(simd::isa::FeatureBit::Vaes) | simd::isa::bit(simd::isa::FeatureBit::Vpclmul);
#endif

template <std::size_t KeyBytes>
void dispatch_seal(std::span<const std::byte, KeyBytes> key,
                   std::span<const std::byte, siv::kNonceBytes> nonce,
                   std::span<const std::byte> aad, std::span<std::byte> data,
                   std::span<std::byte, siv::kTagBytes> tag_out) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime_all(kVaesMask)) {
    siv::vaes::seal<KeyBytes>(key, nonce, aad, data, tag_out);
    return;
  }

  if (simd::isa::has_runtime_all(kAesNiMask)) {
    siv::aesni::seal<KeyBytes>(key, nonce, aad, data, tag_out);
    return;
  }
#endif
  siv::scalar::seal<KeyBytes>(key, nonce, aad, data, tag_out);
}

template <std::size_t KeyBytes>
bool dispatch_verify_tag(std::span<const std::byte, KeyBytes> key,
                         std::span<const std::byte, siv::kNonceBytes> nonce,
                         std::span<const std::byte> aad, std::span<const std::byte> ciphertext,
                         std::span<const std::byte, siv::kTagBytes> tag) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime_all(kVaesMask)) {
    return siv::vaes::verify_tag<KeyBytes>(key, nonce, aad, ciphertext, tag);
  }

  if (simd::isa::has_runtime_all(kAesNiMask)) {
    return siv::aesni::verify_tag<KeyBytes>(key, nonce, aad, ciphertext, tag);
  }
#endif
  return siv::scalar::verify_tag<KeyBytes>(key, nonce, aad, ciphertext, tag);
}

template <std::size_t KeyBytes>
bool dispatch_open(std::span<const std::byte, KeyBytes> key,
                   std::span<const std::byte, siv::kNonceBytes> nonce,
                   std::span<const std::byte> aad, std::span<std::byte> data,
                   std::span<const std::byte, siv::kTagBytes> tag) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime_all(kVaesMask)) {
    return siv::vaes::open<KeyBytes>(key, nonce, aad, data, tag);
  }

  if (simd::isa::has_runtime_all(kAesNiMask)) {
    return siv::aesni::open<KeyBytes>(key, nonce, aad, data, tag);
  }
#endif
  return siv::scalar::open<KeyBytes>(key, nonce, aad, data, tag);
}
}  // namespace

namespace aes128_gcm_siv {
void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept {
  dispatch_seal<KEY_BYTES>(key, nonce, aad, data, tag_out);
}

bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext, TagView tag) noexcept {
  return dispatch_verify_tag<KEY_BYTES>(key, nonce, aad, ciphertext, tag);
}

bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, TagView tag) noexcept {
  return dispatch_open<KEY_BYTES>(key, nonce, aad, data, tag);
}
}  // namespace aes128_gcm_siv

namespace aes256_gcm_siv {
void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept {
  dispatch_seal<KEY_BYTES>(key, nonce, aad, data, tag_out);
}

bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext, TagView tag) noexcept {
  return dispatch_verify_tag<KEY_BYTES>(key, nonce, aad, ciphertext, tag);
}

bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, TagView tag) noexcept {
  return dispatch_open<KEY_BYTES>(key, nonce, aad, data, tag);
}
}  // namespace aes256_gcm_siv
}  // namespace KLIB_NAMESPACE::crypto
