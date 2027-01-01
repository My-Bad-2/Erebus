module;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
#include <immintrin.h>
#endif
#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_aes_gcm_siv;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv::vaes {
namespace {
namespace simd = KLIB_NAMESPACE::simd;

template <std::size_t KeyBytes>
struct KeySchedule {
  static constexpr std::size_t kRounds = kAesRounds<KeyBytes>;
  static constexpr std::size_t kNumKeys = kAesRoundKeys<KeyBytes>;
  std::array<__m256i, kNumKeys> rk256{};
  std::array<__m128i, kNumKeys> rk128{};

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,aes,pclmul,sse4.1")]] void init(
      std::span<const std::byte, KeyBytes> key) noexcept {
    if constexpr (KeyBytes == 16) {
      __m128i k = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data()));
      rk128[0] = k;
      rk128[1] = k = simd::aes128_expand_step<0x01>(k);
      rk128[2] = k = simd::aes128_expand_step<0x02>(k);
      rk128[3] = k = simd::aes128_expand_step<0x04>(k);
      rk128[4] = k = simd::aes128_expand_step<0x08>(k);
      rk128[5] = k = simd::aes128_expand_step<0x10>(k);
      rk128[6] = k = simd::aes128_expand_step<0x20>(k);
      rk128[7] = k = simd::aes128_expand_step<0x40>(k);
      rk128[8] = k = simd::aes128_expand_step<0x80>(k);
      rk128[9] = k = simd::aes128_expand_step<0x1B>(k);
      rk128[10] = simd::aes128_expand_step<0x36>(k);
    } else {
      __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data()));
      __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data() + 16));
      rk128[0] = lo;
      rk128[1] = hi;
      rk128[2] = lo = simd::aes256_expand_step1<0x01>(lo, hi);
      rk128[3] = hi = simd::aes256_expand_step2(lo, hi);
      rk128[4] = lo = simd::aes256_expand_step1<0x02>(lo, hi);
      rk128[5] = hi = simd::aes256_expand_step2(lo, hi);
      rk128[6] = lo = simd::aes256_expand_step1<0x04>(lo, hi);
      rk128[7] = hi = simd::aes256_expand_step2(lo, hi);
      rk128[8] = lo = simd::aes256_expand_step1<0x08>(lo, hi);
      rk128[9] = hi = simd::aes256_expand_step2(lo, hi);
      rk128[10] = lo = simd::aes256_expand_step1<0x10>(lo, hi);
      rk128[11] = hi = simd::aes256_expand_step2(lo, hi);
      rk128[12] = lo = simd::aes256_expand_step1<0x20>(lo, hi);
      rk128[13] = hi = simd::aes256_expand_step2(lo, hi);
      rk128[14] = simd::aes256_expand_step1<0x40>(lo, hi);
    }

    for (std::size_t r = 0; r < kNumKeys; ++r) {
      rk256[r] = _mm256_broadcastsi128_si256(rk128[r]);
    }
  }

  [[gnu::always_inline]] void wipe() noexcept {
    secure_zero(rk256);
    secure_zero(rk128);
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,aes,sse4.1")]] __m128i
  encrypt1(__m128i s) const noexcept {
    s = _mm_xor_si128(s, rk128[0]);
    for (std::size_t r = 1; r < kRounds; ++r) {
      s = simd::aes_enc(s, rk128[r]);
    }

    return simd::aes_enclast(s, rk128[kRounds]);
  }

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq")]] void encrypt4_256(
      __m256i& v0, __m256i& v1) const noexcept {
    __m256i k0 = rk256[0];
    v0 = _mm256_xor_si256(v0, k0);
    v1 = _mm256_xor_si256(v1, k0);
    for (std::size_t r = 1; r < kRounds; ++r) {
      __m256i kr = rk256[r];
      v0 = simd::aes_enc(v0, kr);
      v1 = simd::aes_enc(v1, kr);
    }

    __m256i kl = rk256[kRounds];
    v0 = simd::aes_enclast(v0, kl);
    v1 = simd::aes_enclast(v1, kl);
  }

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq")]] void encrypt8(
      __m256i& v0, __m256i& v1, __m256i& v2, __m256i& v3) const noexcept {
    __m256i k0 = rk256[0];
    v0 = _mm256_xor_si256(v0, k0);
    v1 = _mm256_xor_si256(v1, k0);
    v2 = _mm256_xor_si256(v2, k0);
    v3 = _mm256_xor_si256(v3, k0);
    for (std::size_t r = 1; r < kRounds; ++r) {
      __m256i kr = rk256[r];
      v0 = simd::aes_enc(v0, kr);
      v1 = simd::aes_enc(v1, kr);
      v2 = simd::aes_enc(v2, kr);
      v3 = simd::aes_enc(v3, kr);
    }

    __m256i kl = rk256[kRounds];
    v0 = simd::aes_enclast(v0, kl);
    v1 = simd::aes_enclast(v1, kl);
    v2 = simd::aes_enclast(v2, kl);
    v3 = simd::aes_enclast(v3, kl);
  }
};

struct Polyval {
  std::array<__m128i, 4> h128{};
  std::array<__m256i, 4> p256{};
  __m128i s{};

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,pclmul,sse4.1")]] void init(
      __m128i h1) noexcept {
    __m128i hp[8]{};
    WipeGuard guard{hp};
    hp[0] = h1;
    for (std::size_t i = 1; i < 8; ++i) {
      hp[i] = simd::polyval_mul(hp[i - 1], h1);
    }

    h128[0] = hp[0];
    h128[1] = hp[1];
    h128[2] = hp[2];
    h128[3] = hp[3];
    p256[0] = _mm256_set_m128i(hp[6], hp[7]);
    p256[1] = _mm256_set_m128i(hp[4], hp[5]);
    p256[2] = _mm256_set_m128i(hp[2], hp[3]);
    p256[3] = _mm256_set_m128i(hp[0], hp[1]);
    s = _mm_setzero_si128();
  }

  [[gnu::always_inline]] void wipe() noexcept {
    secure_zero(h128);
    secure_zero(p256);
    secure_zero(s);
  }

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,pclmul,sse4.1")]] void update1(
      __m128i blk) noexcept {
    s = simd::polyval_mul(_mm_xor_si128(s, blk), h128[0]);
  }

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,pclmul,sse4.1")]] void update4(
      __m128i b0, __m128i b1, __m128i b2, __m128i b3) noexcept {
    __m128i lo = _mm_setzero_si128();
    __m128i hi = _mm_setzero_si128();
    __m128i mid = _mm_setzero_si128();
    simd::polyval_accum_unreduced(_mm_xor_si128(s, b0), h128[3], lo, hi, mid);
    simd::polyval_accum_unreduced(b1, h128[2], lo, hi, mid);
    simd::polyval_accum_unreduced(b2, h128[1], lo, hi, mid);
    simd::polyval_accum_unreduced(b3, h128[0], lo, hi, mid);
    s = simd::polyval_finish_accum(lo, hi, mid);
  }

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq")]] void update8(__m256i b0, __m256i b1,
                                                                           __m256i b2,
                                                                           __m256i b3) noexcept {
    // XOR s into the low 128-bit lane of b0 (block M0); upper lane must be zero.
    b0 = _mm256_xor_si256(b0, _mm256_zextsi128_si256(s));
    __m256i lo = _mm256_setzero_si256();
    __m256i hi = _mm256_setzero_si256();
    __m256i mid = _mm256_setzero_si256();
    simd::polyval_accum_unreduced(b0, p256[0], lo, hi, mid);
    simd::polyval_accum_unreduced(b1, p256[1], lo, hi, mid);
    simd::polyval_accum_unreduced(b2, p256[2], lo, hi, mid);
    simd::polyval_accum_unreduced(b3, p256[3], lo, hi, mid);
    __m256i red = simd::polyval_finish_accum(lo, hi, mid);
    s = _mm_xor_si128(_mm256_castsi256_si128(red), _mm256_extracti128_si256(red, 1));
  }

  [[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,pclmul,sse4.1")]] void update_padded(
      std::span<const std::byte> data) noexcept {
    std::size_t off = 0;
    while (off + 128 <= data.size()) {
      const auto* p = reinterpret_cast<const __m256i*>(data.data() + off);
      update8(_mm256_loadu_si256(p + 0), _mm256_loadu_si256(p + 1), _mm256_loadu_si256(p + 2),
              _mm256_loadu_si256(p + 3));
      off += 128;
    }

    if (off + 64 <= data.size()) {
      const auto* p = reinterpret_cast<const __m128i*>(data.data() + off);
      update4(_mm_loadu_si128(p + 0), _mm_loadu_si128(p + 1), _mm_loadu_si128(p + 2),
              _mm_loadu_si128(p + 3));
      off += 64;
    }

    while (off + 16 <= data.size()) {
      update1(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off)));
      off += 16;
    }

    if (off < data.size()) {
      std::array<std::byte, 16> tail{};
      WipeGuard guard{tail};
      std::memcpy(tail.data(), data.data() + off, data.size() - off);
      update1(_mm_loadu_si128(reinterpret_cast<const __m128i*>(tail.data())));
    }
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,pclmul,sse4.1")]] __m128i
  finish_lengths(std::size_t aad_len, std::size_t pt_len) noexcept {
    __m128i len_blk =
        _mm_set_epi64x(static_cast<long long>(static_cast<std::uint64_t>(pt_len) * 8ul),
                       static_cast<long long>(static_cast<std::uint64_t>(aad_len) * 8ul));
    update1(len_blk);
    return s;
  }
};

template <std::size_t KeyBytes>
[[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,aes,pclmul,sse4.1")]] void derive_keys(
    const KeySchedule<KeyBytes>& kgk, std::span<const std::byte, kNonceBytes> nonce,
    __m128i& auth_key, std::array<std::byte, KeyBytes>& enc_key) noexcept {
  std::array<std::byte, 16> nblk{};
  WipeGuard guard{nblk};
  std::memcpy(nblk.data() + 4, nonce.data(), kNonceBytes);
  __m128i base = _mm_loadu_si128(reinterpret_cast<const __m128i*>(nblk.data()));
  __m256i v0 = _mm256_set_m128i(_mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 1)), base);
  __m256i v1 = _mm256_set_m128i(_mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 3)),
                                _mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 2)));
  WipeGuard guard_v{v0, v1};

  if constexpr (KeyBytes == 16) {
    kgk.encrypt4_256(v0, v1);
    auth_key = _mm_unpacklo_epi64(_mm256_castsi256_si128(v0), _mm256_extracti128_si256(v0, 1));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(enc_key.data()),
        _mm_unpacklo_epi64(_mm256_castsi256_si128(v1), _mm256_extracti128_si256(v1, 1)));
  } else {
    __m256i v2 = _mm256_set_m128i(_mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 5)),
                                  _mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 4)));
    __m256i v3 = v2;
    WipeGuard guard_v2{v2, v3};
    kgk.encrypt8(v0, v1, v2, v3);
    auth_key = _mm_unpacklo_epi64(_mm256_castsi256_si128(v0), _mm256_extracti128_si256(v0, 1));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(enc_key.data()),
        _mm_unpacklo_epi64(_mm256_castsi256_si128(v1), _mm256_extracti128_si256(v1, 1)));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(enc_key.data() + 16),
        _mm_unpacklo_epi64(_mm256_castsi256_si128(v2), _mm256_extracti128_si256(v2, 1)));
  }
}

template <std::size_t KeyBytes>
[[nodiscard, gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,aes,pclmul,sse4.1")]] __m128i
finish_tag_vec(const KeySchedule<KeyBytes>& enc_ks, Polyval& pv,
               std::span<const std::byte, kNonceBytes> nonce, std::size_t aad_len,
               std::size_t pt_len) noexcept {
  std::array<std::byte, 16> nblk{};
  WipeGuard guard{nblk};
  std::memcpy(nblk.data(), nonce.data(), kNonceBytes);
  __m128i nv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(nblk.data()));
  __m128i s = _mm_xor_si128(pv.finish_lengths(aad_len, pt_len), nv);
  s = _mm_and_si128(s, _mm_set_epi32(0x7FFFFFFF, -1, -1, -1));
  return enc_ks.encrypt1(s);
}

template <std::size_t KeyBytes>
[[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,aes,sse4.1")]] void ctr_xor(
    const KeySchedule<KeyBytes>& enc_ks, __m128i tag, std::span<std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  __m128i ctr128 = _mm_or_si128(tag, _mm_set_epi32(static_cast<int>(0x80000000u), 0, 0, 0));
  __m256i ctr = _mm256_set_m128i(_mm_add_epi32(ctr128, _mm_set_epi32(0, 0, 0, 1)), ctr128);
  WipeGuard guard{ctr, ctr128};

  __m256i inc2 = _mm256_set_epi32(0, 0, 0, 2, 0, 0, 0, 2);
  __m256i inc4 = _mm256_set_epi32(0, 0, 0, 4, 0, 0, 0, 4);
  __m256i inc6 = _mm256_set_epi32(0, 0, 0, 6, 0, 0, 0, 6);
  __m256i inc8 = _mm256_set_epi32(0, 0, 0, 8, 0, 0, 0, 8);
  __m128i inc1_128 = _mm_set_epi32(0, 0, 0, 1);

  std::size_t off = 0;
  while (off + 128 <= data.size()) {
    __m256i v0 = ctr;
    __m256i v1 = _mm256_add_epi32(ctr, inc2);
    __m256i v2 = _mm256_add_epi32(ctr, inc4);
    __m256i v3 = _mm256_add_epi32(ctr, inc6);
    enc_ks.encrypt8(v0, v1, v2, v3);
    auto* p = reinterpret_cast<__m256i*>(data.data() + off);
    _mm256_storeu_si256(p + 0, _mm256_xor_si256(_mm256_loadu_si256(p + 0), v0));
    _mm256_storeu_si256(p + 1, _mm256_xor_si256(_mm256_loadu_si256(p + 1), v1));
    _mm256_storeu_si256(p + 2, _mm256_xor_si256(_mm256_loadu_si256(p + 2), v2));
    _mm256_storeu_si256(p + 3, _mm256_xor_si256(_mm256_loadu_si256(p + 3), v3));
    ctr = _mm256_add_epi32(ctr, inc8);
    off += 128;
  }

  ctr128 = _mm256_castsi256_si128(ctr);
  while (off + 16 <= data.size()) {
    __m128i ks = enc_ks.encrypt1(ctr128);
    auto* p = reinterpret_cast<__m128i*>(data.data() + off);
    _mm_storeu_si128(p, _mm_xor_si128(_mm_loadu_si128(p), ks));
    ctr128 = _mm_add_epi32(ctr128, inc1_128);
    off += 16;
  }

  if (off < data.size()) {
    std::array<std::byte, 16> ks_bytes{};
    WipeGuard guard_tail{ks_bytes};
    _mm_storeu_si128(reinterpret_cast<__m128i*>(ks_bytes.data()), enc_ks.encrypt1(ctr128));
    for (std::size_t i = 0; i < data.size() - off; ++i) {
      data[off + i] ^= ks_bytes[i];
    }
  }
}

template <std::size_t KeyBytes, bool InPlace>
[[gnu::always_inline, gnu::target("avx2,vaes,vpclmulqdq,aes,pclmul,sse4.1")]] bool
decrypt_and_verify(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad,
    std::conditional_t<InPlace, std::span<std::byte>, std::span<const std::byte>> data,
    std::span<const std::byte, kTagBytes> tag) noexcept {
  KeySchedule<KeyBytes> kgk{};
  KeySchedule<KeyBytes> enc_ks{};
  Polyval pv{};
  __m128i auth_key{};
  std::array<std::byte, KeyBytes> enc_key{};
  __m128i ctr128{};
  __m256i ctr{};
  std::array<std::byte, kTagBytes> expected{};
  WipeGuard guard{kgk, enc_ks, pv, auth_key, enc_key, ctr128, ctr, expected};

  kgk.init(key);
  derive_keys(kgk, nonce, auth_key, enc_key);
  enc_ks.init(enc_key);
  pv.init(auth_key);
  pv.update_padded(aad);

  __m128i tag_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tag.data()));
  ctr128 = _mm_or_si128(tag_vec, _mm_set_epi32(static_cast<int>(0x80000000u), 0, 0, 0));
  ctr = _mm256_set_m128i(_mm_add_epi32(ctr128, _mm_set_epi32(0, 0, 0, 1)), ctr128);
  __m256i inc2 = _mm256_set_epi32(0, 0, 0, 2, 0, 0, 0, 2);
  __m256i inc4 = _mm256_set_epi32(0, 0, 0, 4, 0, 0, 0, 4);
  __m256i inc6 = _mm256_set_epi32(0, 0, 0, 6, 0, 0, 0, 6);
  __m256i inc8 = _mm256_set_epi32(0, 0, 0, 8, 0, 0, 0, 8);
  __m128i inc1_128 = _mm_set_epi32(0, 0, 0, 1);

  std::size_t off = 0;
  while (off + 128 <= data.size()) {
    __m256i v0 = ctr;
    __m256i v1 = _mm256_add_epi32(ctr, inc2);
    __m256i v2 = _mm256_add_epi32(ctr, inc4);
    __m256i v3 = _mm256_add_epi32(ctr, inc6);
    enc_ks.encrypt8(v0, v1, v2, v3);
    if constexpr (InPlace) {
      auto* p = reinterpret_cast<__m256i*>(data.data() + off);
      __m256i p0 = _mm256_xor_si256(_mm256_loadu_si256(p + 0), v0);
      __m256i p1 = _mm256_xor_si256(_mm256_loadu_si256(p + 1), v1);
      __m256i p2 = _mm256_xor_si256(_mm256_loadu_si256(p + 2), v2);
      __m256i p3 = _mm256_xor_si256(_mm256_loadu_si256(p + 3), v3);
      _mm256_storeu_si256(p + 0, p0);
      _mm256_storeu_si256(p + 1, p1);
      _mm256_storeu_si256(p + 2, p2);
      _mm256_storeu_si256(p + 3, p3);
      pv.update8(p0, p1, p2, p3);
    } else {
      const auto* p = reinterpret_cast<const __m256i*>(data.data() + off);
      pv.update8(_mm256_xor_si256(_mm256_loadu_si256(p + 0), v0),
                 _mm256_xor_si256(_mm256_loadu_si256(p + 1), v1),
                 _mm256_xor_si256(_mm256_loadu_si256(p + 2), v2),
                 _mm256_xor_si256(_mm256_loadu_si256(p + 3), v3));
    }

    ctr = _mm256_add_epi32(ctr, inc8);
    off += 128;
  }

  if (off + 64 <= data.size()) {
    __m256i v0 = ctr;
    __m256i v1 = _mm256_add_epi32(ctr, inc2);
    enc_ks.encrypt4_256(v0, v1);
    if constexpr (InPlace) {
      auto* p = reinterpret_cast<__m256i*>(data.data() + off);
      __m256i p0 = _mm256_xor_si256(_mm256_loadu_si256(p + 0), v0);
      __m256i p1 = _mm256_xor_si256(_mm256_loadu_si256(p + 1), v1);
      _mm256_storeu_si256(p + 0, p0);
      _mm256_storeu_si256(p + 1, p1);
      pv.update4(_mm256_castsi256_si128(p0), _mm256_extracti128_si256(p0, 1),
                 _mm256_castsi256_si128(p1), _mm256_extracti128_si256(p1, 1));
    } else {
      const auto* p = reinterpret_cast<const __m256i*>(data.data() + off);
      __m256i p0 = _mm256_xor_si256(_mm256_loadu_si256(p + 0), v0);
      __m256i p1 = _mm256_xor_si256(_mm256_loadu_si256(p + 1), v1);
      pv.update4(_mm256_castsi256_si128(p0), _mm256_extracti128_si256(p0, 1),
                 _mm256_castsi256_si128(p1), _mm256_extracti128_si256(p1, 1));
    }

    ctr = _mm256_add_epi32(ctr, inc4);
    off += 64;
  }

  ctr128 = _mm256_castsi256_si128(ctr);
  while (off + 16 <= data.size()) {
    __m128i ks = enc_ks.encrypt1(ctr128);
    if constexpr (InPlace) {
      auto* p = reinterpret_cast<__m128i*>(data.data() + off);
      __m128i pt = _mm_xor_si128(_mm_loadu_si128(p), ks);
      _mm_storeu_si128(p, pt);
      pv.update1(pt);
    } else {
      const auto* p = reinterpret_cast<const __m128i*>(data.data() + off);
      pv.update1(_mm_xor_si128(_mm_loadu_si128(p), ks));
    }

    ctr128 = _mm_add_epi32(ctr128, inc1_128);
    off += 16;
  }

  if (off < data.size()) {
    std::array<std::byte, 16> ks_bytes{};
    std::array<std::byte, 16> pt{};
    WipeGuard guard_tail{ks_bytes, pt};
    _mm_storeu_si128(reinterpret_cast<__m128i*>(ks_bytes.data()), enc_ks.encrypt1(ctr128));
    for (std::size_t i = 0; i < data.size() - off; ++i) {
      pt[i] = data[off + i] ^ ks_bytes[i];
      if constexpr (InPlace) {
        data[off + i] = pt[i];
      }
    }

    pv.update1(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pt.data())));
  }

  _mm_storeu_si128(reinterpret_cast<__m128i*>(expected.data()),
                   finish_tag_vec(enc_ks, pv, nonce, aad.size(), data.size()));
  bool ok = equal_constant_time(expected, tag);
  if constexpr (InPlace) {
    if (!ok) {
      secure_zero(data);
    }
  }

  return ok;
}
}  // namespace

template <std::size_t KeyBytes>
[[gnu::noinline, gnu::target("avx2,vaes,vpclmulqdq,aes,pclmul,sse4.1")]] void seal(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad, std::span<std::byte> data,
    std::span<std::byte, kTagBytes> tag_out) noexcept {
  {
    KeySchedule<KeyBytes> kgk{};
    KeySchedule<KeyBytes> enc_ks{};
    Polyval pv{};
    __m128i auth_key{};
    std::array<std::byte, KeyBytes> enc_key{};
    WipeGuard guard{kgk, enc_ks, pv, auth_key, enc_key};

    kgk.init(key);
    derive_keys(kgk, nonce, auth_key, enc_key);
    enc_ks.init(enc_key);
    pv.init(auth_key);
    pv.update_padded(aad);
    pv.update_padded(data);

    __m128i tag = finish_tag_vec(enc_ks, pv, nonce, aad.size(), data.size());
    _mm_storeu_si128(reinterpret_cast<__m128i*>(tag_out.data()), tag);
    ctr_xor(enc_ks, tag, data);
  }

  _mm256_zeroupper();
}

template <std::size_t KeyBytes>
[[gnu::noinline, gnu::target("avx2,vaes,vpclmulqdq,aes,pclmul,sse4.1")]] bool verify_tag(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad, std::span<const std::byte> ciphertext,
    std::span<const std::byte, kTagBytes> tag) noexcept {
  bool ok = decrypt_and_verify<KeyBytes, false>(key, nonce, aad, ciphertext, tag);
  _mm256_zeroupper();
  return ok;
}

template <std::size_t KeyBytes>
[[gnu::noinline, gnu::target("avx2,vaes,vpclmulqdq,aes,pclmul,sse4.1")]] bool open(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad, std::span<std::byte> data,
    std::span<const std::byte, kTagBytes> tag) noexcept {
  bool ok = decrypt_and_verify<KeyBytes, true>(key, nonce, aad, data, tag);
  _mm256_zeroupper();
  return ok;
}

template void seal<16>(std::span<const std::byte, 16>, std::span<const std::byte, kNonceBytes>,
                       std::span<const std::byte>, std::span<std::byte>,
                       std::span<std::byte, kTagBytes>) noexcept;
template void seal<32>(std::span<const std::byte, 32>, std::span<const std::byte, kNonceBytes>,
                       std::span<const std::byte>, std::span<std::byte>,
                       std::span<std::byte, kTagBytes>) noexcept;
template bool verify_tag<16>(std::span<const std::byte, 16>,
                             std::span<const std::byte, kNonceBytes>, std::span<const std::byte>,
                             std::span<const std::byte>,
                             std::span<const std::byte, kTagBytes>) noexcept;
template bool verify_tag<32>(std::span<const std::byte, 32>,
                             std::span<const std::byte, kNonceBytes>, std::span<const std::byte>,
                             std::span<const std::byte>,
                             std::span<const std::byte, kTagBytes>) noexcept;
template bool open<16>(std::span<const std::byte, 16>, std::span<const std::byte, kNonceBytes>,
                       std::span<const std::byte>, std::span<std::byte>,
                       std::span<const std::byte, kTagBytes>) noexcept;
template bool open<32>(std::span<const std::byte, 32>, std::span<const std::byte, kNonceBytes>,
                       std::span<const std::byte>, std::span<std::byte>,
                       std::span<const std::byte, kTagBytes>) noexcept;
}  // namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv::vaes
#endif
