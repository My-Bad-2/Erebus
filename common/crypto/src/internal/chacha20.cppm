module;

#include <macros/compiler.h>

module erebus.crypto:internal_chacha20;

import std;
import :chacha20;

namespace KLIB_NAMESPACE::crypto::detail::chacha20 {
// "expand 32-byte k" (RFC 8439 2.3)
inline constexpr std::array SIGMA = {
    0x61707865u,
    0x3320646eu,
    0x79622d32u,
    0x6b206574u,
};

namespace scalar {
void block(crypto::chacha20::KeyView key, std::uint32_t counter, crypto::chacha20::NonceView nonce,
           std::span<std::byte, crypto::chacha20::BLOCK_BYTES> out) noexcept;

template <bool Xor>
void stream(crypto::chacha20::KeyView key, std::uint32_t counter, crypto::chacha20::NonceView nonce,
            std::span<std::byte> data) noexcept;

void hchacha20(crypto::chacha20::KeyView key, crypto::chacha20::HNonceView nonce,
               std::span<std::byte, crypto::chacha20::KEY_BYTES> out) noexcept;
}  // namespace scalar

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace sse {
void block(crypto::chacha20::KeyView key, std::uint32_t counter, crypto::chacha20::NonceView nonce,
           std::span<std::byte, crypto::chacha20::BLOCK_BYTES> out) noexcept;

template <bool Xor>
void stream_4blocks(crypto::chacha20::KeyView key, std::uint32_t& counter,
                    crypto::chacha20::NonceView nonce, std::span<std::byte>& data) noexcept;

template <bool Xor>
void stream_1block(crypto::chacha20::KeyView key, std::uint32_t counter,
                   crypto::chacha20::NonceView nonce, std::span<std::byte> data) noexcept;

void hchacha20(crypto::chacha20::KeyView key, crypto::chacha20::HNonceView nonce,
               std::span<std::byte, crypto::chacha20::KEY_BYTES> out) noexcept;
}  // namespace sse

namespace avx2 {
template <bool Xor>
void stream_8blocks(crypto::chacha20::KeyView key, std::uint32_t& counter,
                    crypto::chacha20::NonceView nonce, std::span<std::byte>& data) noexcept;
}  // namespace avx2
#endif
}  // namespace KLIB_NAMESPACE::crypto::detail::chacha20
