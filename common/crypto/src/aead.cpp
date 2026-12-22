module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;

namespace KLIB_NAMESPACE::crypto {
namespace poly1305 {
namespace {
inline constexpr std::uint64_t MASK44 = (1ul << 44) - 1;
inline constexpr std::uint64_t MASK42 = (1ul << 42) - 1;
}  // namespace

Mac::Mac(KeyView key) noexcept {
  // RFC 8439 §2.5: clear top 4 bits of bytes 3,7,11,15 and bottom 2 bits of bytes 4,8,12.
  std::uint64_t t0 = load_le64(key.subspan(0).first<8>()) & 0x0FFF'FFFC'0FFF'FFFFul;
  std::uint64_t t1 = load_le64(key.subspan(8).first<8>()) & 0x0FFF'FFFC'0FFF'FFFCul;

  m_r0 = t0 & MASK44;
  m_r1 = ((t0 >> 44) | (t1 << 20)) & MASK44;
  m_r2 = t1 >> 24;

  m_s1 = m_r1 * 20;
  m_s2 = m_r2 * 20;

  m_pad0 = load_le64(key.subspan(16).first<8>());
  m_pad1 = load_le64(key.subspan(24).first<8>());
}

void Mac::process_block(std::span<const std::byte, 16> block, bool is_final) noexcept {
  std::uint64_t t0 = load_le64(block.subspan(0).first<8>());
  std::uint64_t t1 = load_le64(block.subspan(8).first<8>());
  std::uint64_t hibit = is_final ? 0 : (1ul << 40);

  m_h0 += t0 & MASK44;
  m_h1 += ((t0 >> 44) | (t1 << 20)) & MASK44;
  m_h2 += (t1 >> 24) | hibit;

  std::uint128_t d0 = static_cast<std::uint128_t>(m_h0) * m_r0 +
                      static_cast<std::uint128_t>(m_h1) * m_s2 +
                      static_cast<std::uint128_t>(m_h2) * m_s1;
  std::uint128_t d1 = static_cast<std::uint128_t>(m_h0) * m_r1 +
                      static_cast<std::uint128_t>(m_h1) * m_r0 +
                      static_cast<std::uint128_t>(m_h2) * m_s2;
  std::uint128_t d2 = static_cast<std::uint128_t>(m_h0) * m_r2 +
                      static_cast<std::uint128_t>(m_h1) * m_r1 +
                      static_cast<std::uint128_t>(m_h2) * m_r0;

  std::uint64_t c = static_cast<std::uint64_t>(d0 >> 44);
  m_h0 = static_cast<std::uint64_t>(d0) & MASK44;
  d1 += c;
  c = static_cast<std::uint64_t>(d1 >> 44);
  m_h1 = static_cast<std::uint64_t>(d1) & MASK44;
  d2 += c;
  c = static_cast<std::uint64_t>(d2 >> 42);
  m_h2 = static_cast<std::uint64_t>(d2) & MASK42;

  m_h0 += c * 5;
  c = m_h0 >> 44;
  m_h0 &= MASK44;
  m_h1 += c;
}

void Mac::update(std::span<const std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  if (m_buf_len > 0) {
    std::size_t take = std::min(16 - m_buf_len, data.size());
    std::memcpy(m_buf.data() + m_buf_len, data.data(), take);
    m_buf_len += take;
    data = data.subspan(take);

    if (m_buf_len == 16) {
      process_block(m_buf, false);
      m_buf_len = 0;
    }
  }

  while (data.size() >= 16) {
    process_block(data.first<16>(), false);
    data = data.subspan(16);
  }

  if (!data.empty()) {
    std::memcpy(m_buf.data(), data.data(), data.size());
    m_buf_len = data.size();
  }
}

void Mac::update_zero_pad16(std::size_t unpadded_len) noexcept {
  std::size_t rem = unpadded_len & 15;
  if (rem != 0) {
    static constexpr std::array<std::byte, 16> ZEROS{};
    update(std::span<const std::byte>{ZEROS.data(), 16 - rem});
  }
}

void Mac::finalize(std::span<std::byte, TAG_BYTES> out) noexcept {
  if (m_buf_len > 0) {
    m_buf[m_buf_len] = std::byte{1};
    for (std::size_t i = m_buf_len + 1; i < 16; ++i) {
      m_buf[i] = std::byte{0};
    }

    process_block(m_buf, true);
    m_buf_len = 0;
  }

  // Full carry propagation.
  std::uint64_t c = m_h1 >> 44;
  m_h1 &= MASK44;
  m_h2 += c;
  c = m_h2 >> 42;
  m_h2 &= MASK42;
  m_h0 += c * 5;
  c = m_h0 >> 44;
  m_h0 &= MASK44;
  m_h1 += c;
  c = m_h1 >> 44;
  m_h1 &= MASK44;
  m_h2 += c;
  c = m_h2 >> 42;
  m_h2 &= MASK42;
  m_h0 += c * 5;

  // Conditional subtraction of p = 2^130 - 5.
  std::uint64_t g0 = m_h0 + 5;
  c = g0 >> 44;
  g0 &= MASK44;
  std::uint64_t g1 = m_h1 + c;
  c = g1 >> 44;
  g1 &= MASK44;
  std::uint64_t g2 = m_h2 + c - (1ul << 42);

  std::uint64_t mask = (g2 >> 63) - 1;
  m_h0 = (m_h0 & ~mask) | (g0 & mask);
  m_h1 = (m_h1 & ~mask) | (g1 & mask);
  m_h2 = (m_h2 & ~mask) | (g2 & mask);

  std::uint64_t f0 = m_h0 | (m_h1 << 44);
  std::uint64_t f1 = (m_h1 >> 20) | (m_h2 << 24);

  std::uint128_t acc = (static_cast<std::uint128_t>(f1) << 64) | f0;
  acc += (static_cast<std::uint128_t>(m_pad1) << 64) | m_pad0;

  store_le64(out.subspan(0).first<8>(), static_cast<std::uint64_t>(acc));
  store_le64(out.subspan(8).first<8>(), static_cast<std::uint64_t>(acc >> 64));
  wipe();
}

void Mac::wipe() noexcept {
  secure_zero(m_r0);
  secure_zero(m_r1);
  secure_zero(m_r2);
  secure_zero(m_s1);
  secure_zero(m_s2);
  secure_zero(m_h0);
  secure_zero(m_h1);
  secure_zero(m_h2);
  secure_zero(m_pad0);
  secure_zero(m_pad1);
  secure_zero(m_buf);
  m_buf_len = 0;
}
}  // namespace poly1305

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
  compute_tag(key, nonce, aad, ciphertext, expected);
  bool ok = equal_constant_time(expected, tag);
  secure_zero(expected);
  return ok;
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
  derive_subkey_and_nonce(key, nonce, subkey, subnonce);
  chacha20_poly1305::seal_in_place(subkey, subnonce, aad, data, tag_out);
  secure_zero(subkey);
  secure_zero(subnonce);
}

bool verify_tag(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext, TagView tag) noexcept {
  chacha20::Key subkey{};
  chacha20::Nonce subnonce{};
  derive_subkey_and_nonce(key, nonce, subkey, subnonce);
  bool ok = chacha20_poly1305::verify_tag(subkey, subnonce, aad, ciphertext, tag);
  secure_zero(subkey);
  secure_zero(subnonce);
  return ok;
}

bool open_in_place(KeyView key, NonceView nonce, std::span<const std::byte> aad,
                   std::span<std::byte> data, TagView tag) noexcept {
  chacha20::Key subkey{};
  chacha20::Nonce subnonce{};
  derive_subkey_and_nonce(key, nonce, subkey, subnonce);
  bool ok = chacha20_poly1305::open_in_place(subkey, subnonce, aad, data, tag);
  secure_zero(subkey);
  secure_zero(subnonce);
  return ok;
}
}  // namespace xchacha20_poly1305
}  // namespace KLIB_NAMESPACE::crypto
