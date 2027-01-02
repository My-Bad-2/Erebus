module;

#include <macros/compiler.h>

module erebus.hash:internal_xxh3_simd;

import std;

namespace KLIB_NAMESPACE::hash::detail::xxh3_simd {
#ifdef __SSE2__
void init_custom_secret_sse2(std::byte* dst, std::uint64_t seed) noexcept;
void accumulate_512_sse2(std::uint64_t* acc, const std::byte* input,
                         const std::byte* secret) noexcept;
void consume_stripes_sse2(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                          std::size_t nb_stripes_per_block, const std::byte* input,
                          std::size_t nb_stripes, const std::byte* secret,
                          std::size_t secret_limit) noexcept;
void hash_long_loop_sse2(std::uint64_t* acc, const std::byte* input, std::size_t len,
                         const std::byte* secret, std::size_t secret_len) noexcept;

void init_custom_secret_avx2(std::byte* dst, std::uint64_t seed) noexcept;
void accumulate_512_avx2(std::uint64_t* acc, const std::byte* input,
                         const std::byte* secret) noexcept;
void consume_stripes_avx2(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                          std::size_t nb_stripes_per_block, const std::byte* input,
                          std::size_t nb_stripes, const std::byte* secret,
                          std::size_t secret_limit) noexcept;
void hash_long_loop_avx2(std::uint64_t* acc, const std::byte* input, std::size_t len,
                         const std::byte* secret, std::size_t secret_len) noexcept;

void init_custom_secret_avx512(std::byte* dst, std::uint64_t seed) noexcept;
void accumulate_512_avx512(std::uint64_t* acc, const std::byte* input,
                           const std::byte* secret) noexcept;
void consume_stripes_avx512(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                            std::size_t nb_stripes_per_block, const std::byte* input,
                            std::size_t nb_stripes, const std::byte* secret,
                            std::size_t secret_limit) noexcept;
void hash_long_loop_avx512(std::uint64_t* acc, const std::byte* input, std::size_t len,
                           const std::byte* secret, std::size_t secret_len) noexcept;
#endif
}  // namespace KLIB_NAMESPACE::hash::detail::xxh3_simd