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
using V = KLIB_NAMESPACE::simd::Vec256;

[[gnu::always_inline, gnu::target("avx2")]] void accum_stripe_avx2(
    __m256i& a0, __m256i& a1, const std::byte* input, const std::byte* secret) noexcept {
  __m256i d0 = V::load(input + 0);
  __m256i d1 = V::load(input + 32);

  __m256i k0 = V::load(secret + 0);
  __m256i k1 = V::load(secret + 32);

  __m256i dk0 = V::bit_xor(d0, k0);
  __m256i dk1 = V::bit_xor(d1, k1);

  __m256i p0 = V::mul_epu32(dk0, V::shuffle_u32<1, 0, 3, 2>(dk0));
  __m256i p1 = V::mul_epu32(dk1, V::shuffle_u32<1, 0, 3, 2>(dk1));

  // In-lane shuffle swaps adjacent 64-bit lanes (i ^ 1) within each 128-bit half.
  a0 = V::add_u64(V::add_u64(a0, V::shuffle_u32<2, 3, 0, 1>(d0)), p0);
  a1 = V::add_u64(V::add_u64(a1, V::shuffle_u32<2, 3, 0, 1>(d1)), p1);
}

[[gnu::always_inline, gnu::target("avx2")]] void accum_stripes_avx2(
    __m256i& a0, __m256i& a1, const std::byte* input, const std::byte* secret,
    std::size_t nb_stripes) noexcept {
  for (std::size_t n = 0; n < nb_stripes; ++n) {
    accum_stripe_avx2(a0, a1, input + n * kStripeLen, secret + n * kSecretConsumeRate);
  }
}

[[nodiscard, gnu::always_inline, gnu::target("avx2")]] __m256i scramble_lane_avx2(
    __m256i a, __m256i key, __m256i prime32) noexcept {
  __m256i dk = V::bit_xor(V::bit_xor(a, V::shr_u64<47>(a)), key);
  __m256i dk_hi = V::shuffle_u32<1, 0, 3, 2>(dk);
  return V::add_u64(V::mul_epu32(dk, prime32), V::shl_u64<32>(V::mul_epu32(dk_hi, prime32)));
}

[[gnu::always_inline, gnu::target("avx2")]] void scramble_avx2(__m256i& a0, __m256i& a1,
                                                               const std::byte* secret) noexcept {
  __m256i prime32 = V::broadcast_u32(kPrime32_1);
  a0 = scramble_lane_avx2(a0, V::load(secret + 0), prime32);
  a1 = scramble_lane_avx2(a1, V::load(secret + 32), prime32);
}
}  // namespace

[[gnu::noinline, gnu::target("avx2")]] void init_custom_secret_avx2(std::byte* dst,
                                                                    std::uint64_t seed) noexcept {
  constexpr std::size_t kIters = kXxh3DefaultSecretSize / 32;
  auto s_pos = static_cast<long long>(seed);
  auto s_neg = static_cast<long long>(std::uint64_t{0} - seed);
  __m256i seed_vec = _mm256_setr_epi64x(s_pos, s_neg, s_pos, s_neg);

  for (std::size_t i = 0; i < kIters; ++i) {
    std::size_t off = i * 32;
    V::store(dst + off, V::add_u64(V::load(kDefaultSecret.data() + off), seed_vec));
  }

  V::zeroupper();
}

[[gnu::noinline, gnu::target("avx2")]] void accumulate_512_avx2(std::uint64_t* acc,
                                                                const std::byte* input,
                                                                const std::byte* secret) noexcept {
  __m256i a0 = V::load(acc + 0);
  __m256i a1 = V::load(acc + 4);
  accum_stripe_avx2(a0, a1, input, secret);
  V::store(acc + 0, a0);
  V::store(acc + 4, a1);
  V::zeroupper();
}

[[gnu::noinline, gnu::target("avx2")]] void consume_stripes_avx2(
    std::uint64_t* acc, std::size_t& nb_stripes_so_far, std::size_t nb_stripes_per_block,
    const std::byte* input, std::size_t nb_stripes, const std::byte* secret,
    std::size_t secret_limit) noexcept {
  __m256i a0 = V::load(acc + 0);
  __m256i a1 = V::load(acc + 4);

  while (nb_stripes > 0) {
    std::size_t to_end = nb_stripes_per_block - nb_stripes_so_far;
    if (nb_stripes >= to_end) {
      accum_stripes_avx2(a0, a1, input, secret + nb_stripes_so_far * kSecretConsumeRate, to_end);
      scramble_avx2(a0, a1, secret + secret_limit);
      input += to_end * kStripeLen;
      nb_stripes -= to_end;
      nb_stripes_so_far = 0;
    } else {
      accum_stripes_avx2(a0, a1, input, secret + nb_stripes_so_far * kSecretConsumeRate,
                         nb_stripes);
      nb_stripes_so_far += nb_stripes;
      break;
    }
  }

  V::store(acc + 0, a0);
  V::store(acc + 4, a1);
  V::zeroupper();
}

[[gnu::noinline, gnu::target("avx2")]] void hash_long_loop_avx2(std::uint64_t* acc,
                                                                const std::byte* input,
                                                                std::size_t len,
                                                                const std::byte* secret,
                                                                std::size_t secret_len) noexcept {
  std::size_t nb_stripes_per_block = (secret_len - kStripeLen) / kSecretConsumeRate;
  std::size_t block_len = kStripeLen * nb_stripes_per_block;
  std::size_t nb_blocks = (len - 1) / block_len;

  __m256i a0 = V::load(acc + 0);
  __m256i a1 = V::load(acc + 4);

  for (std::size_t n = 0; n < nb_blocks; ++n) {
    accum_stripes_avx2(a0, a1, input + n * block_len, secret, nb_stripes_per_block);
    scramble_avx2(a0, a1, secret + secret_len - kStripeLen);
  }

  std::size_t nb_stripes = ((len - 1) - (block_len * nb_blocks)) / kStripeLen;
  accum_stripes_avx2(a0, a1, input + nb_blocks * block_len, secret, nb_stripes);
  accum_stripe_avx2(a0, a1, input + len - kStripeLen,
                    secret + secret_len - kStripeLen - kSecretLastAccStart);

  V::store(acc + 0, a0);
  V::store(acc + 4, a1);
  V::zeroupper();
}
}  // namespace KLIB_NAMESPACE::hash::detail::xxh3_simd
#endif