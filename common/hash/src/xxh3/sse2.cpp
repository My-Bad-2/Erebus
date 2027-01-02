module;

#include <macros/compiler.h>

module erebus.hash;

import std;
import erebus.simd;
import :xxh_common;
import :internal_xxh3_simd;

#ifdef __SSE2__
namespace KLIB_NAMESPACE::hash::detail::xxh3_simd {
namespace {
using S = KLIB_NAMESPACE::simd::Simd<16>;
using Vec = S::Vec;

[[gnu::always_inline]] void accum_stripe_sse2(Vec& a0, Vec& a1, Vec& a2, Vec& a3,
                                              const std::byte* input,
                                              const std::byte* secret) noexcept {
  Vec d0 = S::load(input + 0);
  Vec d1 = S::load(input + 16);
  Vec d2 = S::load(input + 32);
  Vec d3 = S::load(input + 48);

  Vec k0 = S::load(secret + 0);
  Vec k1 = S::load(secret + 16);
  Vec k2 = S::load(secret + 32);
  Vec k3 = S::load(secret + 48);

  // Swap 64-bit halves within each 128-bit lane for acc[i ^ 1] += data_val, then add lo32 * hi32.
  Vec dk0 = S::bit_xor(d0, k0);
  Vec dk1 = S::bit_xor(d1, k1);
  Vec dk2 = S::bit_xor(d2, k2);
  Vec dk3 = S::bit_xor(d3, k3);

  Vec p0 = S::mul_epu32(dk0, S::shuffle_u32<1, 0, 3, 2>(dk0));
  Vec p1 = S::mul_epu32(dk1, S::shuffle_u32<1, 0, 3, 2>(dk1));
  Vec p2 = S::mul_epu32(dk2, S::shuffle_u32<1, 0, 3, 2>(dk2));
  Vec p3 = S::mul_epu32(dk3, S::shuffle_u32<1, 0, 3, 2>(dk3));

  a0 = S::add_u64(S::add_u64(a0, S::shuffle_u32<2, 3, 0, 1>(d0)), p0);
  a1 = S::add_u64(S::add_u64(a1, S::shuffle_u32<2, 3, 0, 1>(d1)), p1);
  a2 = S::add_u64(S::add_u64(a2, S::shuffle_u32<2, 3, 0, 1>(d2)), p2);
  a3 = S::add_u64(S::add_u64(a3, S::shuffle_u32<2, 3, 0, 1>(d3)), p3);
}

[[gnu::always_inline]] void accum_stripes_sse2(Vec& a0, Vec& a1, Vec& a2, Vec& a3,
                                               const std::byte* input, const std::byte* secret,
                                               std::size_t nb_stripes) noexcept {
  for (std::size_t n = 0; n < nb_stripes; ++n) {
    accum_stripe_sse2(a0, a1, a2, a3, input + n * kStripeLen, secret + n * kSecretConsumeRate);
  }
}

[[gnu::always_inline]] Vec scramble_lane_sse2(Vec a, Vec key, Vec prime32) noexcept {
  Vec dk = S::bit_xor(S::bit_xor(a, S::shr_u64<47>(a)), key);
  Vec dk_hi = S::shuffle_u32<1, 0, 3, 2>(dk);
  return S::add_u64(S::mul_epu32(dk, prime32), S::shl_u64<32>(S::mul_epu32(dk_hi, prime32)));
}

[[gnu::always_inline]] void scramble_sse2(Vec& a0, Vec& a1, Vec& a2, Vec& a3,
                                          const std::byte* secret) noexcept {
  Vec prime32 = S::broadcast_u32(kPrime32_1);
  a0 = scramble_lane_sse2(a0, S::load(secret + 0), prime32);
  a1 = scramble_lane_sse2(a1, S::load(secret + 16), prime32);
  a2 = scramble_lane_sse2(a2, S::load(secret + 32), prime32);
  a3 = scramble_lane_sse2(a3, S::load(secret + 48), prime32);
}

[[gnu::always_inline]] void load_acc_sse2(const std::uint64_t* acc, Vec& a0, Vec& a1, Vec& a2,
                                          Vec& a3) noexcept {
  a0 = S::load(acc + 0);
  a1 = S::load(acc + 2);
  a2 = S::load(acc + 4);
  a3 = S::load(acc + 6);
}

[[gnu::always_inline]] void store_acc_sse2(std::uint64_t* acc, Vec a0, Vec a1, Vec a2,
                                           Vec a3) noexcept {
  S::store(acc + 0, a0);
  S::store(acc + 2, a1);
  S::store(acc + 4, a2);
  S::store(acc + 6, a3);
}
}  // namespace

void init_custom_secret_sse2(std::byte* dst, std::uint64_t seed) noexcept {
  constexpr std::size_t kIters = kXxh3DefaultSecretSize / 16;
  Vec seed_vec = S::make_u64(seed, std::uint64_t{0} - seed);
  for (std::size_t i = 0; i < kIters; ++i) {
    std::size_t off = i * 16;
    S::store(dst + off, S::add_u64(S::load(kDefaultSecret.data() + off), seed_vec));
  }
}

void accumulate_512_sse2(std::uint64_t* acc, const std::byte* input,
                         const std::byte* secret) noexcept {
  Vec a0, a1, a2, a3;
  load_acc_sse2(acc, a0, a1, a2, a3);
  accum_stripe_sse2(a0, a1, a2, a3, input, secret);
  store_acc_sse2(acc, a0, a1, a2, a3);
}

void consume_stripes_sse2(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                          std::size_t nb_stripes_per_block, const std::byte* input,
                          std::size_t nb_stripes, const std::byte* secret,
                          std::size_t secret_limit) noexcept {
  Vec a0, a1, a2, a3;
  load_acc_sse2(acc, a0, a1, a2, a3);

  while (nb_stripes > 0) {
    std::size_t to_end = nb_stripes_per_block - nb_stripes_so_far;
    if (nb_stripes >= to_end) {
      accum_stripes_sse2(a0, a1, a2, a3, input, secret + nb_stripes_so_far * kSecretConsumeRate,
                         to_end);
      scramble_sse2(a0, a1, a2, a3, secret + secret_limit);
      input += to_end * kStripeLen;
      nb_stripes -= to_end;
      nb_stripes_so_far = 0;
    } else {
      accum_stripes_sse2(a0, a1, a2, a3, input, secret + nb_stripes_so_far * kSecretConsumeRate,
                         nb_stripes);
      nb_stripes_so_far += nb_stripes;
      break;
    }
  }

  store_acc_sse2(acc, a0, a1, a2, a3);
}

void hash_long_loop_sse2(std::uint64_t* acc, const std::byte* input, std::size_t len,
                         const std::byte* secret, std::size_t secret_len) noexcept {
  std::size_t nb_stripes_per_block = (secret_len - kStripeLen) / kSecretConsumeRate;
  std::size_t block_len = kStripeLen * nb_stripes_per_block;
  std::size_t nb_blocks = (len - 1) / block_len;

  Vec a0, a1, a2, a3;
  load_acc_sse2(acc, a0, a1, a2, a3);

  for (std::size_t n = 0; n < nb_blocks; ++n) {
    accum_stripes_sse2(a0, a1, a2, a3, input + n * block_len, secret, nb_stripes_per_block);
    scramble_sse2(a0, a1, a2, a3, secret + secret_len - kStripeLen);
  }

  std::size_t nb_stripes = ((len - 1) - (block_len * nb_blocks)) / kStripeLen;
  accum_stripes_sse2(a0, a1, a2, a3, input + nb_blocks * block_len, secret, nb_stripes);
  accum_stripe_sse2(a0, a1, a2, a3, input + len - kStripeLen,
                    secret + secret_len - kStripeLen - kSecretLastAccStart);

  store_acc_sse2(acc, a0, a1, a2, a3);
}
}  // namespace KLIB_NAMESPACE::hash::detail::xxh3_simd
#endif