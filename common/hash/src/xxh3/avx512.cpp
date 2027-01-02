module;

#ifdef __SSE2__
#include <immintrin.h>
#endif
#include <macros/compiler.h>

module erebus.hash;

import std;
import erebus.simd;
import :xxh_common;
import :internal_xxh3_simd;

#ifdef __SSE2__
namespace KLIB_NAMESPACE::hash::detail::xxh3_simd {
namespace {
using V = KLIB_NAMESPACE::simd::Vec512;

[[gnu::always_inline, gnu::target("avx512f")]] void accum_stripe_avx512(
    __m512i& acc, const std::byte* input, const std::byte* secret) noexcept {
  __m512i data = V::load(input);
  __m512i key = V::load(secret);
  __m512i dk = V::bit_xor(data, key);
  __m512i prod = V::mul_epu32(dk, V::shuffle_u32<1, 0, 3, 2>(dk));
  // In-lane shuffle swaps adjacent 64-bit lanes (i ^ 1) within each 128-bit quarter.
  acc = V::add_u64(V::add_u64(acc, V::shuffle_u32<2, 3, 0, 1>(data)), prod);
}

[[gnu::always_inline, gnu::target("avx512f")]] void accum_stripes_avx512(
    __m512i& acc, const std::byte* input, const std::byte* secret,
    std::size_t nb_stripes) noexcept {
  for (std::size_t n = 0; n < nb_stripes; ++n) {
    accum_stripe_avx512(acc, input + n * kStripeLen, secret + n * kSecretConsumeRate);
  }
}

[[gnu::always_inline, gnu::target("avx512f")]] void scramble_avx512(
    __m512i& acc, const std::byte* secret) noexcept {
  __m512i prime32 = V::broadcast_u32(kPrime32_1);
  __m512i dk = V::bit_xor(V::bit_xor(acc, V::shr_u64<47>(acc)), V::load(secret));
  __m512i dk_hi = V::shuffle_u32<1, 0, 3, 2>(dk);
  acc = V::add_u64(V::mul_epu32(dk, prime32), V::shl_u64<32>(V::mul_epu32(dk_hi, prime32)));
}
}  // namespace

[[gnu::noinline, gnu::target("avx512f")]] void init_custom_secret_avx512(
    std::byte* dst, std::uint64_t seed) noexcept {
  constexpr std::size_t kIters = kXxh3DefaultSecretSize / 64;
  auto s_pos = static_cast<long long>(seed);
  auto s_neg = static_cast<long long>(std::uint64_t{0} - seed);
  __m512i seed_vec = _mm512_setr_epi64(s_pos, s_neg, s_pos, s_neg, s_pos, s_neg, s_pos, s_neg);

  for (std::size_t i = 0; i < kIters; ++i) {
    std::size_t off = i * 64;
    V::store(dst + off, V::add_u64(V::load(kDefaultSecret.data() + off), seed_vec));
  }

  V::zeroupper();
}

[[gnu::noinline, gnu::target("avx512f")]] void accumulate_512_avx512(
    std::uint64_t* acc, const std::byte* input, const std::byte* secret) noexcept {
  __m512i a = V::load(acc);
  accum_stripe_avx512(a, input, secret);
  V::store(acc, a);
  V::zeroupper();
}

[[gnu::noinline, gnu::target("avx512f")]] void consume_stripes_avx512(
    std::uint64_t* acc, std::size_t& nb_stripes_so_far, std::size_t nb_stripes_per_block,
    const std::byte* input, std::size_t nb_stripes, const std::byte* secret,
    std::size_t secret_limit) noexcept {
  __m512i a = V::load(acc);

  while (nb_stripes > 0) {
    std::size_t to_end = nb_stripes_per_block - nb_stripes_so_far;
    if (nb_stripes >= to_end) {
      accum_stripes_avx512(a, input, secret + nb_stripes_so_far * kSecretConsumeRate, to_end);
      scramble_avx512(a, secret + secret_limit);
      input += to_end * kStripeLen;
      nb_stripes -= to_end;
      nb_stripes_so_far = 0;
    } else {
      accum_stripes_avx512(a, input, secret + nb_stripes_so_far * kSecretConsumeRate, nb_stripes);
      nb_stripes_so_far += nb_stripes;
      break;
    }
  }

  V::store(acc, a);
  V::zeroupper();
}

[[gnu::noinline, gnu::target("avx512f")]] void hash_long_loop_avx512(
    std::uint64_t* acc, const std::byte* input, std::size_t len, const std::byte* secret,
    std::size_t secret_len) noexcept {
  std::size_t nb_stripes_per_block = (secret_len - kStripeLen) / kSecretConsumeRate;
  std::size_t block_len = kStripeLen * nb_stripes_per_block;
  std::size_t nb_blocks = (len - 1) / block_len;

  __m512i a = V::load(acc);

  for (std::size_t n = 0; n < nb_blocks; ++n) {
    accum_stripes_avx512(a, input + n * block_len, secret, nb_stripes_per_block);
    scramble_avx512(a, secret + secret_len - kStripeLen);
  }

  std::size_t nb_stripes = ((len - 1) - (block_len * nb_blocks)) / kStripeLen;
  accum_stripes_avx512(a, input + nb_blocks * block_len, secret, nb_stripes);
  accum_stripe_avx512(a, input + len - kStripeLen,
                      secret + secret_len - kStripeLen - kSecretLastAccStart);

  V::store(acc, a);
  V::zeroupper();
}
}  // namespace KLIB_NAMESPACE::hash::detail::xxh3_simd
#endif