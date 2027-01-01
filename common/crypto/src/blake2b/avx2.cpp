module;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
#include <immintrin.h>
#endif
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

template <std::size_t Round>
[[gnu::always_inline, gnu::target("avx2")]] void run_round(
    __m256i& row0, __m256i& row1, __m256i& row2, __m256i& row3,
    const std::array<std::uint64_t, 16>& m) noexcept {
  using V = simd::Vec256;
  constexpr auto s = SIGMA[Round % 10];
  __m256i c_lo =
      _mm256_setr_epi64x(static_cast<long long>(m[s[0]]), static_cast<long long>(m[s[2]]),
                         static_cast<long long>(m[s[4]]), static_cast<long long>(m[s[6]]));
  __m256i c_hi =
      _mm256_setr_epi64x(static_cast<long long>(m[s[1]]), static_cast<long long>(m[s[3]]),
                         static_cast<long long>(m[s[5]]), static_cast<long long>(m[s[7]]));

  row0 = V::add_u64(V::add_u64(row0, row1), c_lo);
  row3 = V::rotr_u64<32>(V::bit_xor(row3, row0));
  row2 = V::add_u64(row2, row3);
  row1 = V::rotr_u64<24>(V::bit_xor(row1, row2));
  row0 = V::add_u64(V::add_u64(row0, row1), c_hi);
  row3 = V::rotr_u64<16>(V::bit_xor(row3, row0));
  row2 = V::add_u64(row2, row3);
  row1 = V::rotr_u64<63>(V::bit_xor(row1, row2));

  row1 = _mm256_permute4x64_epi64(row1, _MM_SHUFFLE(0, 3, 2, 1));
  row2 = _mm256_permute4x64_epi64(row2, _MM_SHUFFLE(1, 0, 3, 2));
  row3 = _mm256_permute4x64_epi64(row3, _MM_SHUFFLE(2, 1, 0, 3));

  __m256i d_lo =
      _mm256_setr_epi64x(static_cast<long long>(m[s[8]]), static_cast<long long>(m[s[10]]),
                         static_cast<long long>(m[s[12]]), static_cast<long long>(m[s[14]]));
  __m256i d_hi =
      _mm256_setr_epi64x(static_cast<long long>(m[s[9]]), static_cast<long long>(m[s[11]]),
                         static_cast<long long>(m[s[13]]), static_cast<long long>(m[s[15]]));

  row0 = V::add_u64(V::add_u64(row0, row1), d_lo);
  row3 = V::rotr_u64<32>(V::bit_xor(row3, row0));
  row2 = V::add_u64(row2, row3);
  row1 = V::rotr_u64<24>(V::bit_xor(row1, row2));
  row0 = V::add_u64(V::add_u64(row0, row1), d_hi);
  row3 = V::rotr_u64<16>(V::bit_xor(row3, row0));
  row2 = V::add_u64(row2, row3);
  row1 = V::rotr_u64<63>(V::bit_xor(row1, row2));

  row1 = _mm256_permute4x64_epi64(row1, _MM_SHUFFLE(2, 1, 0, 3));
  row2 = _mm256_permute4x64_epi64(row2, _MM_SHUFFLE(1, 0, 3, 2));
  row3 = _mm256_permute4x64_epi64(row3, _MM_SHUFFLE(0, 3, 2, 1));
}
}  // namespace

[[gnu::noinline, gnu::target("avx2")]] void compress_avx2(
    std::array<std::uint64_t, 8>& h, const std::array<std::uint64_t, 8>& iv,
    std::span<const std::byte, Blake2b::BLOCK_BYTES> block, std::uint128_t total,
    bool last) noexcept {
  {
    using V = simd::Vec256;
    std::array<std::uint64_t, 16> m{};
    __m256i row0{};
    __m256i row1{};
    __m256i row2{};
    __m256i row3{};
    WipeGuard guard{m, row0, row1, row2, row3};

    for (std::size_t i = 0; i < 16; ++i) {
      m[i] = load_le64(block.subspan(8 * i).template first<8>());
    }

    row0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(h.data()));
    row1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(h.data() + 4));
    row2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(iv.data()));
    row3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(iv.data() + 4));
    __m256i t_mask = _mm256_setr_epi64x(
        static_cast<long long>(static_cast<std::uint64_t>(total)),
        static_cast<long long>(static_cast<std::uint64_t>(total >> 64)), last ? -1l : 0l, 0l);
    row3 = V::bit_xor(row3, t_mask);

    __m256i init0 = row0;
    __m256i init1 = row1;

    run_round<0>(row0, row1, row2, row3, m);
    run_round<1>(row0, row1, row2, row3, m);
    run_round<2>(row0, row1, row2, row3, m);
    run_round<3>(row0, row1, row2, row3, m);
    run_round<4>(row0, row1, row2, row3, m);
    run_round<5>(row0, row1, row2, row3, m);
    run_round<6>(row0, row1, row2, row3, m);
    run_round<7>(row0, row1, row2, row3, m);
    run_round<8>(row0, row1, row2, row3, m);
    run_round<9>(row0, row1, row2, row3, m);
    run_round<10>(row0, row1, row2, row3, m);
    run_round<11>(row0, row1, row2, row3, m);

    _mm256_storeu_si256(reinterpret_cast<__m256i*>(h.data()),
                        V::bit_xor(init0, V::bit_xor(row0, row2)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(h.data() + 4),
                        V::bit_xor(init1, V::bit_xor(row1, row3)));
  }

  _mm256_zeroupper();
}
}  // namespace KLIB_NAMESPACE::crypto::detail::blake2b
#endif
