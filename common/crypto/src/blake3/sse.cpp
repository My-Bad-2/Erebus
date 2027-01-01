module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_blake3;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace KLIB_NAMESPACE::crypto::detail::blake3 {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
using S = simd::Simd<16>;
using Vec = S::Vec;

[[gnu::always_inline]] void g_sse(std::array<Vec, 16>& s, std::size_t a, std::size_t b,
                                  std::size_t c, std::size_t d, Vec mx, Vec my) noexcept {
  s[a] = S::add_u32(S::add_u32(s[a], s[b]), mx);
  s[d] = S::template rotr_u32<16>(S::bit_xor(s[d], s[a]));
  s[c] = S::add_u32(s[c], s[d]);
  s[b] = S::template rotr_u32<12>(S::bit_xor(s[b], s[c]));
  s[a] = S::add_u32(S::add_u32(s[a], s[b]), my);
  s[d] = S::template rotr_u32<8>(S::bit_xor(s[d], s[a]));
  s[c] = S::add_u32(s[c], s[d]);
  s[b] = S::template rotr_u32<7>(S::bit_xor(s[b], s[c]));
}

template <std::size_t Round>
[[gnu::always_inline]] void run_round_sse(std::array<Vec, 16>& s,
                                          const std::array<Vec, 16>& m) noexcept {
  constexpr auto idx = MSG_SCHEDULE[Round];
  g_sse(s, 0, 4, 8, 12, m[idx[0]], m[idx[1]]);
  g_sse(s, 1, 5, 9, 13, m[idx[2]], m[idx[3]]);
  g_sse(s, 2, 6, 10, 14, m[idx[4]], m[idx[5]]);
  g_sse(s, 3, 7, 11, 15, m[idx[6]], m[idx[7]]);
  g_sse(s, 0, 5, 10, 15, m[idx[8]], m[idx[9]]);
  g_sse(s, 1, 6, 11, 12, m[idx[10]], m[idx[11]]);
  g_sse(s, 2, 7, 8, 13, m[idx[12]], m[idx[13]]);
  g_sse(s, 3, 4, 9, 14, m[idx[14]], m[idx[15]]);
}

template <std::size_t... R>
[[gnu::always_inline]] void run_rounds_sse(std::array<Vec, 16>& s, const std::array<Vec, 16>& m,
                                           std::index_sequence<R...>) noexcept {
  (run_round_sse<R>(s, m), ...);
}
}  // namespace

std::array<Cv, 4> hash_4_chunks_sse(std::span<const std::byte, 4 * Blake3::CHUNK_BYTES> chunks,
                                    const Cv& key_words, std::uint64_t chunk_counter,
                                    std::uint8_t flags) noexcept {
  constexpr std::size_t BLOCKS_PER_CHUNK = Blake3::CHUNK_BYTES / Blake3::BLOCK_BYTES;

  std::array<Vec, 8> cv{};
  std::array<Vec, 16> m{};
  std::array<Vec, 16> v{};
  WipeGuard guard{cv, m, v};

  for (std::size_t i = 0; i < 8; ++i) {
    cv[i] = S::broadcast_u32(key_words[i]);
  }

  Vec counter_lo = S::make_u32(
      static_cast<std::uint32_t>(chunk_counter + 0), static_cast<std::uint32_t>(chunk_counter + 1),
      static_cast<std::uint32_t>(chunk_counter + 2), static_cast<std::uint32_t>(chunk_counter + 3));
  Vec counter_hi = S::make_u32(static_cast<std::uint32_t>((chunk_counter + 0) >> 32),
                               static_cast<std::uint32_t>((chunk_counter + 1) >> 32),
                               static_cast<std::uint32_t>((chunk_counter + 2) >> 32),
                               static_cast<std::uint32_t>((chunk_counter + 3) >> 32));
  Vec iv0 = S::broadcast_u32(BLAKE3_IV[0]);
  Vec iv1 = S::broadcast_u32(BLAKE3_IV[1]);
  Vec iv2 = S::broadcast_u32(BLAKE3_IV[2]);
  Vec iv3 = S::broadcast_u32(BLAKE3_IV[3]);
  Vec block_len_v = S::broadcast_u32(Blake3::BLOCK_BYTES);

  const std::byte* c0 = chunks.data() + 0 * Blake3::CHUNK_BYTES;
  const std::byte* c1 = chunks.data() + 1 * Blake3::CHUNK_BYTES;
  const std::byte* c2 = chunks.data() + 2 * Blake3::CHUNK_BYTES;
  const std::byte* c3 = chunks.data() + 3 * Blake3::CHUNK_BYTES;

  for (std::size_t b = 0; b < BLOCKS_PER_CHUNK; ++b) {
    std::size_t off = b * Blake3::BLOCK_BYTES;
    for (std::size_t q = 0; q < 4; ++q) {
      std::size_t woff = off + q * 16;
      Vec r0 = S::load(c0 + woff);
      Vec r1 = S::load(c1 + woff);
      Vec r2 = S::load(c2 + woff);
      Vec r3 = S::load(c3 + woff);
      S::transpose4x4_u32(r0, r1, r2, r3);
      m[q * 4 + 0] = r0;
      m[q * 4 + 1] = r1;
      m[q * 4 + 2] = r2;
      m[q * 4 + 3] = r3;
    }

    std::uint32_t block_flags = flags;
    if (b == 0) {
      block_flags |= FLAG_CHUNK_START;
    }

    if (b + 1 == BLOCKS_PER_CHUNK) {
      block_flags |= FLAG_CHUNK_END;
    }

    v[0] = cv[0];
    v[1] = cv[1];
    v[2] = cv[2];
    v[3] = cv[3];
    v[4] = cv[4];
    v[5] = cv[5];
    v[6] = cv[6];
    v[7] = cv[7];
    v[8] = iv0;
    v[9] = iv1;
    v[10] = iv2;
    v[11] = iv3;
    v[12] = counter_lo;
    v[13] = counter_hi;
    v[14] = block_len_v;
    v[15] = S::broadcast_u32(block_flags);

    run_rounds_sse(v, m, std::make_index_sequence<7>{});

    for (std::size_t i = 0; i < 8; ++i) {
      cv[i] = S::bit_xor(v[i], v[i + 8]);
    }
  }

  S::transpose4x4_u32(cv[0], cv[1], cv[2], cv[3]);
  S::transpose4x4_u32(cv[4], cv[5], cv[6], cv[7]);

  std::array<Cv, 4> out{};
  for (std::size_t k = 0; k < 4; ++k) {
    S::store(out[k].data(), cv[k]);
    S::store(out[k].data() + 4, cv[4 + k]);
  }

  return out;
}
}  // namespace KLIB_NAMESPACE::crypto::detail::blake3
#endif
