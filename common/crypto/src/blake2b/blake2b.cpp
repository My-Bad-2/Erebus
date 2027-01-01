module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_blake2b;

namespace KLIB_NAMESPACE::crypto {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
namespace b2 = detail::blake2b;

[[gnu::always_inline]] void mix(std::uint64_t& a, std::uint64_t& b, std::uint64_t& c,
                                std::uint64_t& d, std::uint64_t x, std::uint64_t y) noexcept {
  a = a + b + x;
  d = std::rotr(d ^ a, 32);
  c = c + d;
  b = std::rotr(b ^ c, 24);
  a = a + b + y;
  d = std::rotr(d ^ a, 16);
  c = c + d;
  b = std::rotr(b ^ c, 63);
}

template <std::size_t Round>
void run_round(std::array<std::uint64_t, 16>& v, const std::array<std::uint64_t, 16>& m) noexcept {
  constexpr auto s = b2::SIGMA[Round % 10];
  mix(v[0], v[4], v[8], v[12], m[s[0]], m[s[1]]);
  mix(v[1], v[5], v[9], v[13], m[s[2]], m[s[3]]);
  mix(v[2], v[6], v[10], v[14], m[s[4]], m[s[5]]);
  mix(v[3], v[7], v[11], v[15], m[s[6]], m[s[7]]);
  mix(v[0], v[5], v[10], v[15], m[s[8]], m[s[9]]);
  mix(v[1], v[6], v[11], v[12], m[s[10]], m[s[11]]);
  mix(v[2], v[7], v[8], v[13], m[s[12]], m[s[13]]);
  mix(v[3], v[4], v[9], v[14], m[s[14]], m[s[15]]);
}

template <std::size_t... R>
[[gnu::always_inline]] void run_rounds(std::array<std::uint64_t, 16>& v,
                                       const std::array<std::uint64_t, 16>& m,
                                       std::index_sequence<R...>) noexcept {
  (run_round<R>(v, m), ...);
}
}  // namespace

Blake2b& Blake2b::operator=(const Blake2b& other) noexcept {
  if (this != &other) {
    wipe();
    m_h = other.m_h;
    m_total = other.m_total;
    m_buf = other.m_buf;
    m_buf_len = other.m_buf_len;
    m_digest_bytes = other.m_digest_bytes;
  }

  return *this;
}

Blake2b::Blake2b(Blake2b&& other) noexcept
    : m_h(other.m_h),
      m_total(other.m_total),
      m_buf(other.m_buf),
      m_buf_len(other.m_buf_len),
      m_digest_bytes(other.m_digest_bytes) {
  other.wipe();
}

Blake2b& Blake2b::operator=(Blake2b&& other) noexcept {
  if (this != &other) {
    wipe();
    m_h = other.m_h;
    m_total = other.m_total;
    m_buf = other.m_buf;
    m_buf_len = other.m_buf_len;
    m_digest_bytes = other.m_digest_bytes;
    other.wipe();
  }

  return *this;
}

void Blake2b::compress(std::span<const std::byte, BLOCK_BYTES> block, bool last) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime(simd::isa::FeatureBit::Avx2)) {
    b2::compress_avx2(m_h, IV, block, m_total, last);
    return;
  }

  if (simd::isa::has_runtime(simd::isa::FeatureBit::Sse2)) {
    b2::compress_sse(m_h, IV, block, m_total, last);
    return;
  }
#endif
  std::array<std::uint64_t, 16> m{};
  std::array<std::uint64_t, 16> v{};
  detail::WipeGuard guard{m, v};

  for (std::size_t i = 0; i < 16; ++i) {
    m[i] = load_le64(block.subspan(8 * i).template first<8>());
  }

  for (std::size_t i = 0; i < 8; ++i) {
    v[i] = m_h[i];
    v[i + 8] = IV[i];
  }

  v[12] ^= static_cast<std::uint64_t>(m_total);
  v[13] ^= static_cast<std::uint64_t>(m_total >> 64);
  if (last) {
    v[14] = ~v[14];
  }

  run_rounds(v, m, std::make_index_sequence<12>{});

  for (std::size_t i = 0; i < 8; ++i) {
    m_h[i] ^= v[i] ^ v[i + 8];
  }
}

void Blake2b::update(std::span<const std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  // A full buffer plus more input proves the buffered block is not final.
  if (m_buf_len == BLOCK_BYTES) {
    m_total += BLOCK_BYTES;
    compress(m_buf, false);
    m_buf_len = 0;
  }

  if (m_buf_len > 0) {
    std::size_t take = std::min(data.size(), BLOCK_BYTES - m_buf_len);
    std::memcpy(m_buf.data() + m_buf_len, data.data(), take);
    m_buf_len += static_cast<std::uint32_t>(take);
    data = data.subspan(take);

    if (data.empty()) {
      return;
    }

    m_total += BLOCK_BYTES;
    compress(m_buf, false);
    m_buf_len = 0;
  }

  // Keep at least 1 byte buffered so finalize() can set the last-block flag.
  while (data.size() > BLOCK_BYTES) {
    m_total += BLOCK_BYTES;
    compress(data.first<BLOCK_BYTES>(), false);
    data = data.subspan(BLOCK_BYTES);
  }

  std::memcpy(m_buf.data(), data.data(), data.size());
  m_buf_len = static_cast<std::uint32_t>(data.size());
}

void Blake2b::finalize(std::span<std::byte> out) noexcept {
  m_total += m_buf_len;
  if (m_buf_len < BLOCK_BYTES) {
    std::memset(m_buf.data() + m_buf_len, 0, BLOCK_BYTES - m_buf_len);
  }

  compress(m_buf, true);

  std::array<std::byte, MAX_DIGEST_BYTES> digest{};
  detail::WipeGuard guard{digest};
  for (std::size_t i = 0; i < 8; ++i) {
    store_le64(std::span{digest}.subspan(8 * i).first<8>(), m_h[i]);
  }

  std::size_t n = std::min<std::size_t>(out.size(), m_digest_bytes);
  if (n != 0) {
    std::memcpy(out.data(), digest.data(), n);
  }

  wipe();
}

void Blake2b::wipe() noexcept {
  secure_zero(m_h);
  secure_zero(m_buf);
  m_total = 0;
  m_buf_len = 0;
}

void Blake2b::hash(std::span<std::byte> out, std::span<const std::byte> in,
                   std::span<const std::byte> key) noexcept {
  if (out.empty()) {
    return;
  }

  Blake2b state{out.size(), key};
  state.update(in);
  state.finalize(out);
}
}  // namespace KLIB_NAMESPACE::crypto
