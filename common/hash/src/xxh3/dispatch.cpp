module;

#include <macros/compiler.h>

module erebus.hash;

import std;
import erebus.simd;
import :xxh_common;
import :internal_xxh3_simd;

namespace KLIB_NAMESPACE::hash::detail {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
}  // namespace

void xxh3_init_custom_secret(std::byte* dst, std::uint64_t seed) noexcept {
#ifdef __SSE2__
  std::uint32_t mask = simd::isa::runtime_mask();
  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx512)) != 0) {
    xxh3_simd::init_custom_secret_avx512(dst, seed);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx2)) != 0) {
    xxh3_simd::init_custom_secret_avx2(dst, seed);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Sse2)) != 0) {
    xxh3_simd::init_custom_secret_sse2(dst, seed);
    return;
  }
#endif

  derive_secret_scalar(dst, seed);
}

void xxh3_accumulate_512(std::uint64_t* acc, const std::byte* input,
                         const std::byte* secret) noexcept {
#ifdef __SSE2__
  std::uint32_t mask = simd::isa::runtime_mask();
  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx512)) != 0) {
    xxh3_simd::accumulate_512_avx512(acc, input, secret);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx2)) != 0) {
    xxh3_simd::accumulate_512_avx2(acc, input, secret);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Sse2)) != 0) {
    xxh3_simd::accumulate_512_sse2(acc, input, secret);
    return;
  }
#endif

  xxh3_accumulate_512_scalar(acc, input, secret);
}

void xxh3_consume_stripes(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                          std::size_t nb_stripes_per_block, const std::byte* input,
                          std::size_t nb_stripes, const std::byte* secret,
                          std::size_t secret_limit) noexcept {
#ifdef __SSE2__
  std::uint32_t mask = simd::isa::runtime_mask();
  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx512)) != 0) {
    xxh3_simd::consume_stripes_avx512(acc, nb_stripes_so_far, nb_stripes_per_block, input,
                                      nb_stripes, secret, secret_limit);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx2)) != 0) {
    xxh3_simd::consume_stripes_avx2(acc, nb_stripes_so_far, nb_stripes_per_block, input, nb_stripes,
                                    secret, secret_limit);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Sse2)) != 0) {
    xxh3_simd::consume_stripes_sse2(acc, nb_stripes_so_far, nb_stripes_per_block, input, nb_stripes,
                                    secret, secret_limit);
    return;
  }
#endif

  xxh3_consume_stripes_scalar(acc, nb_stripes_so_far, nb_stripes_per_block, input, nb_stripes,
                              secret, secret_limit);
}

void xxh3_hash_long_loop(std::uint64_t* acc, const std::byte* input, std::size_t len,
                         const std::byte* secret, std::size_t secret_len) noexcept {
#ifdef __SSE2__
  std::uint32_t mask = simd::isa::runtime_mask();
  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx512)) != 0) {
    xxh3_simd::hash_long_loop_avx512(acc, input, len, secret, secret_len);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Avx2)) != 0) {
    xxh3_simd::hash_long_loop_avx2(acc, input, len, secret, secret_len);
    return;
  }

  if ((mask & simd::isa::bit(simd::isa::FeatureBit::Sse2)) != 0) {
    xxh3_simd::hash_long_loop_sse2(acc, input, len, secret, secret_len);
    return;
  }
#endif

  xxh3_hash_long_loop_scalar(acc, input, len, secret, secret_len);
}
}  // namespace KLIB_NAMESPACE::hash::detail