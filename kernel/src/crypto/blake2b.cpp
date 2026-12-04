#include "crypto/blake2b.hpp"

#include <algorithm>
#include <bit>

namespace kernel::crypto {
namespace {
// Only the 10 unique rows (RFC 7693 2.7); rounds 10-11 wrap via Round % 10.
constexpr std::array<std::array<std::uint8_t, 16>, 10> SIGMA = {{
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
    {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
    {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
    {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
    {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
}};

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
  constexpr auto s = SIGMA[Round % 10];
  mix(v[0], v[4], v[8], v[12], m[s[0]], m[s[1]]);
  mix(v[1], v[5], v[9], v[13], m[s[2]], m[s[3]]);
  mix(v[2], v[6], v[10], v[14], m[s[4]], m[s[5]]);
  mix(v[3], v[7], v[11], v[15], m[s[6]], m[s[7]]);
  mix(v[0], v[5], v[10], v[15], m[s[8]], m[s[9]]);
  mix(v[1], v[6], v[11], v[12], m[s[10]], m[s[11]]);
  mix(v[2], v[7], v[8], v[13], m[s[12]], m[s[13]]);
  mix(v[3], v[4], v[9], v[14], m[s[14]], m[s[15]]);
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
  std::array<std::uint64_t, 16> m{};
  for (std::size_t i = 0; i < 16; ++i) {
    m[i] = load_le64(block.subspan(8 * i).template first<8>());
  }

  std::array<std::uint64_t, 16> v{};
  for (std::size_t i = 0; i < 8; ++i) {
    v[i] = m_h[i];
    v[i + 8] = IV[i];
  }

  v[12] ^= static_cast<std::uint64_t>(m_total);
  v[13] ^= static_cast<std::uint64_t>(m_total >> 64);
  if (last) {
    v[14] = ~v[14];
  }

  [&]<std::size_t... R>(std::index_sequence<R...>) {
    (run_round<R>(v, m), ...);
  }(std::make_index_sequence<12>{});

  for (int i = 0; i < 8; ++i) {
    m_h[i] ^= v[i] ^ v[i + 8];
  }

  secure_zero(m);
  secure_zero(v);
}

void Blake2b::update(std::span<const std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  // If the buffer is already full, more input proves it is not the final block.
  if (m_buf_len == BLOCK_BYTES) {
    m_total += BLOCK_BYTES;
    compress(m_buf, false);
    m_buf_len = 0;
  }

  // Top off a partially filled buffer first.
  if (m_buf_len > 0) {
    const std::size_t take = std::min(data.size(), BLOCK_BYTES - m_buf_len);
    klib::memcpy(m_buf.data() + m_buf_len, data.data(), take);
    m_buf_len += static_cast<std::uint32_t>(take);
    data = data.subspan(take);

    if (data.empty()) {
      return;
    }

    m_total += BLOCK_BYTES;
    compress(m_buf, false);
    m_buf_len = 0;
  }

  // Compress full blocks directly from input, keeping at least 1 byte buffer for finalize()
  while (data.size() > BLOCK_BYTES) {
    m_total += BLOCK_BYTES;
    compress(data.first<BLOCK_BYTES>(), false);
    data = data.subspan(BLOCK_BYTES);
  }

  klib::memcpy(m_buf.data(), data.data(), data.size());
  m_buf_len = static_cast<std::uint32_t>(data.size());
}

void Blake2b::finalize(std::span<std::byte> out) noexcept {
  m_total += m_buf_len;
  if (m_buf_len < BLOCK_BYTES) {
    klib::memset(m_buf.data() + m_buf_len, 0, BLOCK_BYTES - m_buf_len);
  }

  compress(m_buf, true);

  std::array<std::byte, MAX_DIGEST_BYTES> digest;
  for (std::size_t i = 0; i < 8; ++i) {
    store_le64(std::span{digest}.subspan(8 * i).first<8>(), m_h[i]);
  }

  const std::size_t n = std::min<std::size_t>(out.size(), m_digest_bytes);
  if (n != 0) {
    klib::memcpy(out.data(), digest.data(), n);
  }

  secure_zero(digest);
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
}  // namespace kernel::crypto
