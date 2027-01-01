module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_blake2b;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace KLIB_NAMESPACE::crypto::detail::blake2b {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
using S = simd::Simd<16>;
using Vec = S::Vec;

[[gnu::always_inline]] void g_sse(Vec& a0, Vec& a1, Vec& b0, Vec& b1, Vec& c0, Vec& c1, Vec& d0,
                                  Vec& d1, Vec x0, Vec x1, Vec y0, Vec y1) noexcept {
  a0 = S::add_u64(S::add_u64(a0, b0), x0);
  a1 = S::add_u64(S::add_u64(a1, b1), x1);
  d0 = S::template rotr_u64<32>(S::bit_xor(d0, a0));
  d1 = S::template rotr_u64<32>(S::bit_xor(d1, a1));
  c0 = S::add_u64(c0, d0);
  c1 = S::add_u64(c1, d1);
  b0 = S::template rotr_u64<24>(S::bit_xor(b0, c0));
  b1 = S::template rotr_u64<24>(S::bit_xor(b1, c1));
  a0 = S::add_u64(S::add_u64(a0, b0), y0);
  a1 = S::add_u64(S::add_u64(a1, b1), y1);
  d0 = S::template rotr_u64<16>(S::bit_xor(d0, a0));
  d1 = S::template rotr_u64<16>(S::bit_xor(d1, a1));
  c0 = S::add_u64(c0, d0);
  c1 = S::add_u64(c1, d1);
  b0 = S::template rotr_u64<63>(S::bit_xor(b0, c0));
  b1 = S::template rotr_u64<63>(S::bit_xor(b1, c1));
}

[[gnu::always_inline]] void diag(Vec& lo, Vec& hi, int shift) noexcept {
  if (shift == 1) {
    Vec nlo = S::unpacklo_u64(S::unpackhi_u64(lo, lo), hi);
    Vec nhi = S::unpacklo_u64(S::unpackhi_u64(hi, hi), lo);
    lo = nlo;
    hi = nhi;
  } else if (shift == 2) {
    Vec tmp = lo;
    lo = hi;
    hi = tmp;
  } else {
    Vec nlo = S::unpacklo_u64(S::unpackhi_u64(hi, hi), lo);
    Vec nhi = S::unpacklo_u64(S::unpackhi_u64(lo, lo), hi);
    lo = nlo;
    hi = nhi;
  }
}
}  // namespace

void compress_sse(std::array<std::uint64_t, 8>& h, const std::array<std::uint64_t, 8>& iv,
                  std::span<const std::byte, Blake2b::BLOCK_BYTES> block, std::uint128_t total,
                  bool last) noexcept {
  std::array<std::uint64_t, 16> m{};
  Vec r0l{};
  Vec r0h{};
  Vec r1l{};
  Vec r1h{};
  Vec r2l{};
  Vec r2h{};
  Vec r3l{};
  Vec r3h{};
  WipeGuard guard{m, r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h};

  for (std::size_t i = 0; i < 16; ++i) {
    m[i] = load_le64(block.subspan(8 * i).template first<8>());
  }

  r0l = S::load(h.data());
  r0h = S::load(h.data() + 2);
  r1l = S::load(h.data() + 4);
  r1h = S::load(h.data() + 6);
  r2l = S::load(iv.data());
  r2h = S::load(iv.data() + 2);
  r3l = S::bit_xor(S::load(iv.data() + 4), S::make_u64(static_cast<std::uint64_t>(total),
                                                       static_cast<std::uint64_t>(total >> 64)));
  r3h = S::bit_xor(S::load(iv.data() + 6), S::make_u64(last ? ~0ul : 0ul, 0ul));

  Vec i0l = r0l;
  Vec i0h = r0h;
  Vec i1l = r1l;
  Vec i1h = r1h;

  for (std::size_t r = 0; r < 12; ++r) {
    const auto& s = SIGMA[r % 10];
    g_sse(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, S::make_u64(m[s[0]], m[s[2]]),
          S::make_u64(m[s[4]], m[s[6]]), S::make_u64(m[s[1]], m[s[3]]),
          S::make_u64(m[s[5]], m[s[7]]));
    diag(r1l, r1h, 1);
    diag(r2l, r2h, 2);
    diag(r3l, r3h, 3);
    g_sse(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, S::make_u64(m[s[8]], m[s[10]]),
          S::make_u64(m[s[12]], m[s[14]]), S::make_u64(m[s[9]], m[s[11]]),
          S::make_u64(m[s[13]], m[s[15]]));
    diag(r1l, r1h, 3);
    diag(r2l, r2h, 2);
    diag(r3l, r3h, 1);
  }

  S::store(h.data(), S::bit_xor(i0l, S::bit_xor(r0l, r2l)));
  S::store(h.data() + 2, S::bit_xor(i0h, S::bit_xor(r0h, r2h)));
  S::store(h.data() + 4, S::bit_xor(i1l, S::bit_xor(r1l, r3l)));
  S::store(h.data() + 6, S::bit_xor(i1h, S::bit_xor(r1h, r3h)));
}
}  // namespace KLIB_NAMESPACE::crypto::detail::blake2b
#endif
