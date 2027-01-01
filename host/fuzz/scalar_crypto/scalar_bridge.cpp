#include "scalar_crypto.hpp"

import erebus.crypto;

namespace host::scalar_crypto {
void chacha20_block(std::span<const std::byte, 32> key, std::uint32_t counter,
                    std::span<const std::byte, 12> nonce, std::span<std::byte, 64> out) noexcept {
  klib::crypto::chacha20::block(key, counter, nonce, out);
}

void chacha20_keystream(std::span<const std::byte, 32> key, std::uint32_t counter,
                        std::span<const std::byte, 12> nonce, std::span<std::byte> out) noexcept {
  klib::crypto::chacha20::keystream(key, counter, nonce, out);
}

void chacha20_xor_stream(std::span<const std::byte, 32> key, std::uint32_t counter,
                         std::span<const std::byte, 12> nonce, std::span<std::byte> data) noexcept {
  klib::crypto::chacha20::xor_stream(key, counter, nonce, data);
}

void hchacha20(std::span<const std::byte, 32> key, std::span<const std::byte, 16> nonce,
               std::span<std::byte, 32> out) noexcept {
  klib::crypto::chacha20::hchacha20(key, nonce, out);
}

void poly1305_mac(std::span<const std::byte, 32> key, std::span<const std::byte> data,
                  std::span<std::byte, 16> tag_out) noexcept {
  klib::crypto::poly1305::Mac mac{key};
  mac.update(data);
  mac.finalize(tag_out);
}

void chacha20_poly1305_seal(std::span<const std::byte, 32> key,
                            std::span<const std::byte, 12> nonce, std::span<const std::byte> aad,
                            std::span<std::byte> data, std::span<std::byte, 16> tag_out) noexcept {
  klib::crypto::chacha20_poly1305::seal_in_place(key, nonce, aad, data, tag_out);
}

bool chacha20_poly1305_open(std::span<const std::byte, 32> key,
                            std::span<const std::byte, 12> nonce, std::span<const std::byte> aad,
                            std::span<std::byte> data,
                            std::span<const std::byte, 16> tag) noexcept {
  return klib::crypto::chacha20_poly1305::open_in_place(key, nonce, aad, data, tag);
}

void xchacha20_poly1305_seal(std::span<const std::byte, 32> key,
                             std::span<const std::byte, 24> nonce, std::span<const std::byte> aad,
                             std::span<std::byte> data, std::span<std::byte, 16> tag_out) noexcept {
  klib::crypto::xchacha20_poly1305::seal_in_place(key, nonce, aad, data, tag_out);
}

bool xchacha20_poly1305_open(std::span<const std::byte, 32> key,
                             std::span<const std::byte, 24> nonce, std::span<const std::byte> aad,
                             std::span<std::byte> data,
                             std::span<const std::byte, 16> tag) noexcept {
  return klib::crypto::xchacha20_poly1305::open_in_place(key, nonce, aad, data, tag);
}

void blake3_hash(std::span<std::byte> out, std::span<const std::byte> in) noexcept {
  klib::crypto::Blake3::hash(out, in);
}

void blake3_hash_keyed(std::span<std::byte> out, std::span<const std::byte> in,
                       std::span<const std::byte, 32> key) noexcept {
  klib::crypto::Blake3::hash_keyed(out, in, key);
}

void blake3_hash_derive_key(std::span<std::byte> out, std::string_view context,
                            std::span<const std::byte> material) noexcept {
  klib::crypto::Blake3::hash_derive_key(out, context, material);
}

void blake3_hash_seek(std::uint64_t seek, std::span<std::byte> out,
                      std::span<const std::byte> in) noexcept {
  klib::crypto::Blake3 h{};
  h.update(in);
  h.finalize_seek(seek, out);
}

void aes128_gcm_siv_seal(std::span<const std::byte, 16> key, std::span<const std::byte, 12> nonce,
                         std::span<const std::byte> aad, std::span<std::byte> data,
                         std::span<std::byte, 16> tag_out) noexcept {
  klib::crypto::aes128_gcm_siv::seal_in_place(key, nonce, aad, data, tag_out);
}

bool aes128_gcm_siv_open(std::span<const std::byte, 16> key, std::span<const std::byte, 12> nonce,
                         std::span<const std::byte> aad, std::span<std::byte> data,
                         std::span<const std::byte, 16> tag) noexcept {
  return klib::crypto::aes128_gcm_siv::open_in_place(key, nonce, aad, data, tag);
}

void aes256_gcm_siv_seal(std::span<const std::byte, 32> key, std::span<const std::byte, 12> nonce,
                         std::span<const std::byte> aad, std::span<std::byte> data,
                         std::span<std::byte, 16> tag_out) noexcept {
  klib::crypto::aes256_gcm_siv::seal_in_place(key, nonce, aad, data, tag_out);
}

bool aes256_gcm_siv_open(std::span<const std::byte, 32> key, std::span<const std::byte, 12> nonce,
                         std::span<const std::byte> aad, std::span<std::byte> data,
                         std::span<const std::byte, 16> tag) noexcept {
  return klib::crypto::aes256_gcm_siv::open_in_place(key, nonce, aad, data, tag);
}
}  // namespace host::scalar_crypto
