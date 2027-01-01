#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#define HOST_SCALAR_API __attribute__((visibility("default")))

namespace host::scalar_crypto {
HOST_SCALAR_API void chacha20_block(std::span<const std::byte, 32> key, std::uint32_t counter,
                                    std::span<const std::byte, 12> nonce,
                                    std::span<std::byte, 64> out) noexcept;

HOST_SCALAR_API void chacha20_keystream(std::span<const std::byte, 32> key, std::uint32_t counter,
                                        std::span<const std::byte, 12> nonce,
                                        std::span<std::byte> out) noexcept;

HOST_SCALAR_API void chacha20_xor_stream(std::span<const std::byte, 32> key, std::uint32_t counter,
                                         std::span<const std::byte, 12> nonce,
                                         std::span<std::byte> data) noexcept;

HOST_SCALAR_API void hchacha20(std::span<const std::byte, 32> key,
                               std::span<const std::byte, 16> nonce,
                               std::span<std::byte, 32> out) noexcept;

HOST_SCALAR_API void poly1305_mac(std::span<const std::byte, 32> key,
                                  std::span<const std::byte> data,
                                  std::span<std::byte, 16> tag_out) noexcept;

HOST_SCALAR_API void chacha20_poly1305_seal(std::span<const std::byte, 32> key,
                                            std::span<const std::byte, 12> nonce,
                                            std::span<const std::byte> aad,
                                            std::span<std::byte> data,
                                            std::span<std::byte, 16> tag_out) noexcept;

[[nodiscard]] HOST_SCALAR_API bool chacha20_poly1305_open(
    std::span<const std::byte, 32> key, std::span<const std::byte, 12> nonce,
    std::span<const std::byte> aad, std::span<std::byte> data,
    std::span<const std::byte, 16> tag) noexcept;

HOST_SCALAR_API void xchacha20_poly1305_seal(std::span<const std::byte, 32> key,
                                             std::span<const std::byte, 24> nonce,
                                             std::span<const std::byte> aad,
                                             std::span<std::byte> data,
                                             std::span<std::byte, 16> tag_out) noexcept;

[[nodiscard]] HOST_SCALAR_API bool xchacha20_poly1305_open(
    std::span<const std::byte, 32> key, std::span<const std::byte, 24> nonce,
    std::span<const std::byte> aad, std::span<std::byte> data,
    std::span<const std::byte, 16> tag) noexcept;

HOST_SCALAR_API void blake3_hash(std::span<std::byte> out, std::span<const std::byte> in) noexcept;

HOST_SCALAR_API void blake3_hash_keyed(std::span<std::byte> out, std::span<const std::byte> in,
                                       std::span<const std::byte, 32> key) noexcept;

HOST_SCALAR_API void blake3_hash_derive_key(std::span<std::byte> out, std::string_view context,
                                            std::span<const std::byte> material) noexcept;

HOST_SCALAR_API void blake3_hash_seek(std::uint64_t seek, std::span<std::byte> out,
                                      std::span<const std::byte> in) noexcept;

HOST_SCALAR_API void aes128_gcm_siv_seal(std::span<const std::byte, 16> key,
                                         std::span<const std::byte, 12> nonce,
                                         std::span<const std::byte> aad, std::span<std::byte> data,
                                         std::span<std::byte, 16> tag_out) noexcept;

[[nodiscard]] HOST_SCALAR_API bool aes128_gcm_siv_open(std::span<const std::byte, 16> key,
                                                       std::span<const std::byte, 12> nonce,
                                                       std::span<const std::byte> aad,
                                                       std::span<std::byte> data,
                                                       std::span<const std::byte, 16> tag) noexcept;

HOST_SCALAR_API void aes256_gcm_siv_seal(std::span<const std::byte, 32> key,
                                         std::span<const std::byte, 12> nonce,
                                         std::span<const std::byte> aad, std::span<std::byte> data,
                                         std::span<std::byte, 16> tag_out) noexcept;

[[nodiscard]] HOST_SCALAR_API bool aes256_gcm_siv_open(std::span<const std::byte, 32> key,
                                                       std::span<const std::byte, 12> nonce,
                                                       std::span<const std::byte> aad,
                                                       std::span<std::byte> data,
                                                       std::span<const std::byte, 16> tag) noexcept;
}  // namespace host::scalar_crypto
