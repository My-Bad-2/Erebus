module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import :bytes;
import :internal_wipe;

namespace KLIB_NAMESPACE::crypto {
namespace chacha20_poly1305 {
namespace {
void compute_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                 std::span<const std::byte> ciphertext,
                 std::span<std::byte, TAG_BYTES> tag_out) noexcept {
  std::array<std::byte, chacha20::BLOCK_BYTES> block0{};
  chacha20::block(key, 0, nonce, block0);

  poly1305::Mac mac{std::span<const std::byte, 32>{block0.data(), 32}};
  secure_zero(block0);

  mac.update(aad);
  mac.update_zero_pad16(aad.size());
  mac.update(ciphertext);
  mac.update_zero_pad16(ciphertext.size());

  std::array<std::byte, 16> lens{};
  store_le64(std::span<std::byte, 8>{lens.data(), 8}, aad.size());
  store_le64(std::span<std::byte, 8>{lens.data() + 8, 8}, ciphertext.size());
  mac.update(lens);
  mac.finalize(tag_out);
}
}  // namespace

void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept {
  chacha20::xor_stream(key, 1, nonce, data);
  compute_tag(key, nonce, aad, data, tag_out);
}

bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext, TagView tag) noexcept {
  Tag expected{};
  detail::WipeGuard guard{expected};
  compute_tag(key, nonce, aad, ciphertext, expected);
  return equal_constant_time(expected, tag);
}

bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, TagView tag) noexcept {
  if (!verify_tag(key, nonce, aad, data, tag)) [[unlikely]] {
    return false;
  }

  chacha20::xor_stream(key, 1, nonce, data);
  return true;
}
}  // namespace chacha20_poly1305

namespace xchacha20_poly1305 {
namespace {
void derive_subkey_and_nonce(KeyView key, NonceView nonce, chacha20::Key& subkey,
                             chacha20::Nonce& subnonce) noexcept {
  chacha20::hchacha20(key, nonce.first<16>(), subkey);
  subnonce = {};
  std::memcpy(subnonce.data() + 4, nonce.data() + 16, 8);
}
}  // namespace

void seal_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, std::span<std::byte, TAG_BYTES> tag_out) noexcept {
  chacha20::Key subkey{};
  chacha20::Nonce subnonce{};
  detail::WipeGuard guard{subkey, subnonce};
  derive_subkey_and_nonce(key, nonce, subkey, subnonce);
  chacha20_poly1305::seal_in_place(subkey, subnonce, aad, data, tag_out);
}

bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext, TagView tag) noexcept {
  chacha20::Key subkey{};
  chacha20::Nonce subnonce{};
  detail::WipeGuard guard{subkey, subnonce};
  derive_subkey_and_nonce(key, nonce, subkey, subnonce);
  return chacha20_poly1305::verify_tag(subkey, subnonce, aad, ciphertext, tag);
}

bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, TagView tag) noexcept {
  chacha20::Key subkey{};
  chacha20::Nonce subnonce{};
  detail::WipeGuard guard{subkey, subnonce};
  derive_subkey_and_nonce(key, nonce, subkey, subnonce);
  return chacha20_poly1305::open_in_place(subkey, subnonce, aad, data, tag);
}
}  // namespace xchacha20_poly1305
}  // namespace KLIB_NAMESPACE::crypto
