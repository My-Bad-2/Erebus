#include "crypto/siphash.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <utility>

namespace KLIB_NAMESPACE::crypto {
namespace {
[[gnu::always_inline]] void sip_round(std::uint64_t& a, std::uint64_t& b, std::uint64_t& c,
                                      std::uint64_t& d) noexcept {
  a += b;
  b = std::rotl(b, 13);
  b ^= a;
  a = std::rotl(a, 32);

  c += d;
  d = std::rotl(d, 16);
  d ^= c;

  a += d;
  d = std::rotl(d, 21);
  d ^= a;

  c += b;
  b = std::rotl(b, 17);
  b ^= c;
  c = std::rotl(c, 32);
}

template <std::size_t Rounds>
[[gnu::always_inline]] void run_rounds(std::uint64_t& a, std::uint64_t& b, std::uint64_t& c,
                                       std::uint64_t& d) noexcept {
  [&]<std::size_t... I>(std::index_sequence<I...>) noexcept {
    ((static_cast<void>(I), sip_round(a, b, c, d)), ...);
  }(std::make_index_sequence<Rounds>{});
}

[[nodiscard, gnu::always_inline]] std::uint64_t pack_tail_block(std::span<const std::byte> tail,
                                                                std::uint64_t total_len) noexcept {
  std::uint64_t b = (total_len & 0xffULL) << 56;
  switch (tail.size()) {
    case 7:
      b |= static_cast<std::uint64_t>(tail[6]) << 48;
      [[fallthrough]];
    case 6:
      b |= static_cast<std::uint64_t>(tail[5]) << 40;
      [[fallthrough]];
    case 5:
      b |= static_cast<std::uint64_t>(tail[4]) << 32;
      [[fallthrough]];
    case 4:
      b |= static_cast<std::uint64_t>(tail[3]) << 24;
      [[fallthrough]];
    case 3:
      b |= static_cast<std::uint64_t>(tail[2]) << 16;
      [[fallthrough]];
    case 2:
      b |= static_cast<std::uint64_t>(tail[1]) << 8;
      [[fallthrough]];
    case 1:
      b |= static_cast<std::uint64_t>(tail[0]);
      break;
    default:
      break;
  }

  return b;
}
}  // namespace

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
SipHash<C, D>& SipHash<C, D>::operator=(const SipHash& other) noexcept {
  if (this != &other) {
    wipe();
    m_v = other.m_v;
    m_buf = other.m_buf;
    m_total_len = other.m_total_len;
    m_buf_len = other.m_buf_len;
    m_mode = other.m_mode;
  }

  return *this;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
SipHash<C, D>::SipHash(SipHash&& other) noexcept
    : m_v(other.m_v),
      m_buf(other.m_buf),
      m_total_len(other.m_total_len),
      m_buf_len(other.m_buf_len),
      m_mode(other.m_mode) {
  other.wipe();
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
SipHash<C, D>& SipHash<C, D>::operator=(SipHash&& other) noexcept {
  if (this != &other) {
    wipe();
    m_v = other.m_v;
    m_buf = other.m_buf;
    m_total_len = other.m_total_len;
    m_buf_len = other.m_buf_len;
    m_mode = other.m_mode;
    other.wipe();
  }

  return *this;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
void SipHash<C, D>::compress_word(std::uint64_t m) noexcept {
  std::uint64_t a = m_v[0];
  std::uint64_t b = m_v[1];
  std::uint64_t c = m_v[2];
  std::uint64_t d = m_v[3];

  d ^= m;
  run_rounds<C>(a, b, c, d);
  a ^= m;

  m_v = {a, b, c, d};
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
void SipHash<C, D>::update(std::span<const std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  m_total_len += data.size();

  if (m_buf_len > 0) {
    std::size_t take = std::min(data.size(), BLOCK_BYTES - m_buf_len);
    std::memcpy(m_buf.data() + m_buf_len, data.data(), take);
    m_buf_len = static_cast<std::uint8_t>(m_buf_len + take);
    data = data.subspan(take);

    if (m_buf_len < BLOCK_BYTES) {
      return;
    }

    compress_word(load_le64(m_buf));
    m_buf_len = 0;
  }

  // Keep state in local registers across consecutive full 8-byte blocks.
  if (data.size() >= BLOCK_BYTES) {
    std::uint64_t a = m_v[0];
    std::uint64_t b = m_v[1];
    std::uint64_t c = m_v[2];
    std::uint64_t d = m_v[3];

    while (data.size() >= BLOCK_BYTES) {
      std::uint64_t m = load_le64(data.template first<BLOCK_BYTES>());
      d ^= m;
      run_rounds<C>(a, b, c, d);
      a ^= m;
      data = data.subspan(BLOCK_BYTES);
    }

    m_v = {a, b, c, d};
  }

  if (!data.empty()) {
    std::memcpy(m_buf.data(), data.data(), data.size());
    m_buf_len = static_cast<std::uint8_t>(data.size());
  }
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
std::uint64_t SipHash<C, D>::finish_final_block() noexcept {
  std::uint64_t block = pack_tail_block(std::span{m_buf}.first(m_buf_len), m_total_len);
  compress_word(block);

  std::uint64_t a = m_v[0];
  std::uint64_t b = m_v[1];
  std::uint64_t c = m_v[2];
  std::uint64_t d = m_v[3];

  c ^= (m_mode == OutputMode::Bits128) ? 0xEE : 0xFF;
  run_rounds<D>(a, b, c, d);

  m_v = {a, b, c, d};
  return a ^ b ^ c ^ d;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
std::uint64_t SipHash<C, D>::finalize64() noexcept {
  assert(m_mode == OutputMode::Bits64);
  std::uint64_t h = finish_final_block();
  wipe();
  return h;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
typename SipHash<C, D>::Digest128 SipHash<C, D>::finalize128() noexcept {
  assert(m_mode == OutputMode::Bits128);
  std::uint64_t h0 = finish_final_block();
  std::uint64_t a = m_v[0];
  std::uint64_t b = m_v[1] ^ 0xDD;
  std::uint64_t c = m_v[2];
  std::uint64_t d = m_v[3];

  run_rounds<D>(a, b, c, d);
  std::uint64_t h1 = a ^ b ^ c ^ d;

  Digest128 out{};
  store_le64(std::span{out}.template first<8>(), h0);
  store_le64(std::span{out}.template last<8>(), h1);

  wipe();
  return out;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
void SipHash<C, D>::finalize(std::span<std::byte> out) noexcept {
  if (m_mode == OutputMode::Bits128) {
    Digest128 digest = finalize128();
    const std::size_t n = std::min(out.size(), DIGEST128_BYTES);
    if (n != 0) {
      std::memcpy(out.data(), digest.data(), n);
    }

    secure_zero(digest);
  } else {
    Digest64 digest{};
    store_le64(digest, finalize64());
    const std::size_t n = std::min(out.size(), DIGEST64_BYTES);
    if (n != 0) {
      std::memcpy(out.data(), digest.data(), n);
    }

    secure_zero(digest);
  }
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
void SipHash<C, D>::wipe() noexcept {
  secure_zero(m_v);
  secure_zero(m_buf);
  m_total_len = 0;
  m_buf_len = 0;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
std::uint64_t SipHash<C, D>::hash64(std::uint64_t k0, std::uint64_t k1,
                                    std::span<const std::byte> in) noexcept {
  std::uint64_t a = IV[0] ^ k0;
  std::uint64_t b = IV[1] ^ k1;
  std::uint64_t c = IV[2] ^ k0;
  std::uint64_t d = IV[3] ^ k1;

  const std::uint64_t total_len = in.size();
  while (in.size() >= BLOCK_BYTES) {
    const std::uint64_t m = load_le64(in.template first<BLOCK_BYTES>());
    d ^= m;
    run_rounds<C>(a, b, c, d);
    a ^= m;
    in = in.subspan(BLOCK_BYTES);
  }

  const std::uint64_t block = pack_tail_block(in, total_len);
  d ^= block;
  run_rounds<C>(a, b, c, d);
  a ^= block;

  c ^= 0xFF;
  run_rounds<D>(a, b, c, d);

  return a ^ b ^ c ^ d;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
typename SipHash<C, D>::Digest128 SipHash<C, D>::hash128(std::uint64_t k0, std::uint64_t k1,
                                                         std::span<const std::byte> in) noexcept {
  std::uint64_t a = IV[0] ^ k0;
  std::uint64_t b = IV[1] ^ k1 ^ 0xEE;
  std::uint64_t c = IV[2] ^ k0;
  std::uint64_t d = IV[3] ^ k1;

  const std::uint64_t total_len = in.size();
  while (in.size() >= BLOCK_BYTES) {
    const std::uint64_t m = load_le64(in.template first<BLOCK_BYTES>());
    d ^= m;
    run_rounds<C>(a, b, c, d);
    a ^= m;
    in = in.subspan(BLOCK_BYTES);
  }

  const std::uint64_t block = pack_tail_block(in, total_len);
  d ^= block;
  run_rounds<C>(a, b, c, d);
  a ^= block;

  c ^= 0xEE;
  run_rounds<D>(a, b, c, d);
  const std::uint64_t h0 = a ^ b ^ c ^ d;

  b ^= 0xDD;
  run_rounds<D>(a, b, c, d);
  const std::uint64_t h1 = a ^ b ^ c ^ d;

  Digest128 out{};
  store_le64(std::span{out}.template first<8>(), h0);
  store_le64(std::span{out}.template last<8>(), h1);
  return out;
}

template <std::size_t C, std::size_t D>
  requires(C >= 1 && D >= 1)
void SipHash<C, D>::hash(std::span<std::byte> out, std::span<const std::byte> in,
                         KeyView key) noexcept {
  if (out.empty()) {
    return;
  }

  if (out.size() >= DIGEST128_BYTES) {
    Digest128 digest = hash128(key, in);
    std::memcpy(out.data(), digest.data(), DIGEST128_BYTES);
    secure_zero(digest);
  } else {
    Digest64 digest{};
    store_le64(digest, hash64(key, in));
    std::memcpy(out.data(), digest.data(), std::min(out.size(), DIGEST64_BYTES));
    secure_zero(digest);
  }
}

template class SipHash<2, 4>;
template class SipHash<1, 3>;
}  // namespace KLIB_NAMESPACE::crypto
