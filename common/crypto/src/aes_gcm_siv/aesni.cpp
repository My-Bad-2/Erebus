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
namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv::aesni {
namespace {
namespace simd = KLIB_NAMESPACE::simd;

template <std::size_t KeyBytes>
struct KeySchedule {
  static constexpr std::size_t kRounds = kAesRounds<KeyBytes>;
  static constexpr std::size_t kNumKeys = kAesRoundKeys<KeyBytes>;
  std::array<__m128i, kNumKeys> rk{};

  [[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void init(
      std::span<const std::byte, KeyBytes> key) noexcept {
    if constexpr (KeyBytes == 16) {
      __m128i k = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data()));
      rk[0] = k;
      rk[1] = k = simd::aes128_expand_step<0x01>(k);
      rk[2] = k = simd::aes128_expand_step<0x02>(k);
      rk[3] = k = simd::aes128_expand_step<0x04>(k);
      rk[4] = k = simd::aes128_expand_step<0x08>(k);
      rk[5] = k = simd::aes128_expand_step<0x10>(k);
      rk[6] = k = simd::aes128_expand_step<0x20>(k);
      rk[7] = k = simd::aes128_expand_step<0x40>(k);
      rk[8] = k = simd::aes128_expand_step<0x80>(k);
      rk[9] = k = simd::aes128_expand_step<0x1B>(k);
      rk[10] = simd::aes128_expand_step<0x36>(k);
    } else {
      __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data()));
      __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data() + 16));
      rk[0] = lo;
      rk[1] = hi;
      rk[2] = lo = simd::aes256_expand_step1<0x01>(lo, hi);
      rk[3] = hi = simd::aes256_expand_step2(lo, hi);
      rk[4] = lo = simd::aes256_expand_step1<0x02>(lo, hi);
      rk[5] = hi = simd::aes256_expand_step2(lo, hi);
      rk[6] = lo = simd::aes256_expand_step1<0x04>(lo, hi);
      rk[7] = hi = simd::aes256_expand_step2(lo, hi);
      rk[8] = lo = simd::aes256_expand_step1<0x08>(lo, hi);
      rk[9] = hi = simd::aes256_expand_step2(lo, hi);
      rk[10] = lo = simd::aes256_expand_step1<0x10>(lo, hi);
      rk[11] = hi = simd::aes256_expand_step2(lo, hi);
      rk[12] = lo = simd::aes256_expand_step1<0x20>(lo, hi);
      rk[13] = hi = simd::aes256_expand_step2(lo, hi);
      rk[14] = simd::aes256_expand_step1<0x40>(lo, hi);
    }
  }

  [[gnu::always_inline]] void wipe() noexcept { secure_zero(rk); }

  [[nodiscard, gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] __m128i encrypt1(
      __m128i s) const noexcept {
    s = _mm_xor_si128(s, rk[0]);
    for (std::size_t r = 1; r < kRounds; ++r) {
      s = simd::aes_enc(s, rk[r]);
    }

    return simd::aes_enclast(s, rk[kRounds]);
  }

  [[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void encrypt2(
      __m128i& s0, __m128i& s1) const noexcept {
    __m128i k0 = rk[0];
    s0 = _mm_xor_si128(s0, k0);
    s1 = _mm_xor_si128(s1, k0);
    for (std::size_t r = 1; r < kRounds; ++r) {
      __m128i kr = rk[r];
      s0 = simd::aes_enc(s0, kr);
      s1 = simd::aes_enc(s1, kr);
    }

    __m128i kl = rk[kRounds];
    s0 = simd::aes_enclast(s0, kl);
    s1 = simd::aes_enclast(s1, kl);
  }

  [[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void encrypt4(
      __m128i& s0, __m128i& s1, __m128i& s2, __m128i& s3) const noexcept {
    __m128i k0 = rk[0];
    s0 = _mm_xor_si128(s0, k0);
    s1 = _mm_xor_si128(s1, k0);
    s2 = _mm_xor_si128(s2, k0);
    s3 = _mm_xor_si128(s3, k0);
    for (std::size_t r = 1; r < kRounds; ++r) {
      __m128i kr = rk[r];
      s0 = simd::aes_enc(s0, kr);
      s1 = simd::aes_enc(s1, kr);
      s2 = simd::aes_enc(s2, kr);
      s3 = simd::aes_enc(s3, kr);
    }

    __m128i kl = rk[kRounds];
    s0 = simd::aes_enclast(s0, kl);
    s1 = simd::aes_enclast(s1, kl);
    s2 = simd::aes_enclast(s2, kl);
    s3 = simd::aes_enclast(s3, kl);
  }
};

struct Polyval {
  std::array<__m128i, 4> h{};
  __m128i s{};

  [[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void init(__m128i h1) noexcept {
    h[0] = h1;
    h[1] = simd::polyval_mul(h1, h1);
    h[2] = simd::polyval_mul(h[1], h1);
    h[3] = simd::polyval_mul(h[2], h1);
    s = _mm_setzero_si128();
  }

  [[gnu::always_inline]] void wipe() noexcept {
    secure_zero(h);
    secure_zero(s);
  }

  [[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void update1(__m128i blk) noexcept {
    s = simd::polyval_mul(_mm_xor_si128(s, blk), h[0]);
  }

  [[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void update4(__m128i b0, __m128i b1,
                                                                        __m128i b2,
                                                                        __m128i b3) noexcept {
    __m128i lo = _mm_setzero_si128();
    __m128i hi = _mm_setzero_si128();
    __m128i mid = _mm_setzero_si128();
    simd::polyval_accum_unreduced(_mm_xor_si128(s, b0), h[3], lo, hi, mid);
    simd::polyval_accum_unreduced(b1, h[2], lo, hi, mid);
    simd::polyval_accum_unreduced(b2, h[1], lo, hi, mid);
    simd::polyval_accum_unreduced(b3, h[0], lo, hi, mid);
    s = simd::polyval_finish_accum(lo, hi, mid);
  }

  [[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void update_padded(
      std::span<const std::byte> data) noexcept {
    std::size_t off = 0;
    while (off + 64 <= data.size()) {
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

  [[nodiscard, gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] __m128i finish_lengths(
      std::size_t aad_len, std::size_t pt_len) noexcept {
    __m128i len_blk =
        _mm_set_epi64x(static_cast<long long>(static_cast<std::uint64_t>(pt_len) * 8ul),
                       static_cast<long long>(static_cast<std::uint64_t>(aad_len) * 8ul));
    update1(len_blk);
    return s;
  }
};

template <std::size_t KeyBytes>
[[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void derive_keys(
    const KeySchedule<KeyBytes>& kgk, std::span<const std::byte, kNonceBytes> nonce,
    __m128i& auth_key, std::array<std::byte, KeyBytes>& enc_key) noexcept {
  std::array<std::byte, 16> nblk{};
  __m128i b0{};
  __m128i b1{};
  __m128i b2{};
  __m128i b3{};
  WipeGuard guard{nblk, b0, b1, b2, b3};

  std::memcpy(nblk.data() + 4, nonce.data(), kNonceBytes);
  __m128i base = _mm_loadu_si128(reinterpret_cast<const __m128i*>(nblk.data()));
  b0 = base;
  b1 = _mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 1));
  b2 = _mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 2));
  b3 = _mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 3));
  kgk.encrypt4(b0, b1, b2, b3);
  auth_key = _mm_unpacklo_epi64(b0, b1);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(enc_key.data()), _mm_unpacklo_epi64(b2, b3));

  if constexpr (KeyBytes == 32) {
    __m128i b4 = _mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 4));
    __m128i b5 = _mm_add_epi32(base, _mm_set_epi32(0, 0, 0, 5));
    WipeGuard guard2{b4, b5};
    kgk.encrypt2(b4, b5);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(enc_key.data() + 16), _mm_unpacklo_epi64(b4, b5));
  }
}

template <std::size_t KeyBytes>
[[nodiscard, gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] __m128i finish_tag_vec(
    const KeySchedule<KeyBytes>& enc_ks, Polyval& pv, std::span<const std::byte, kNonceBytes> nonce,
    std::size_t aad_len, std::size_t pt_len) noexcept {
  std::array<std::byte, 16> nblk{};
  WipeGuard guard{nblk};
  std::memcpy(nblk.data(), nonce.data(), kNonceBytes);
  __m128i nv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(nblk.data()));
  __m128i s = _mm_xor_si128(pv.finish_lengths(aad_len, pt_len), nv);
  s = _mm_and_si128(s, _mm_set_epi32(0x7FFFFFFF, -1, -1, -1));
  return enc_ks.encrypt1(s);
}

[[nodiscard, gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] __m128i load_ctr_base(
    __m128i tag) noexcept {
  return _mm_or_si128(tag, _mm_set_epi32(static_cast<int>(0x80000000u), 0, 0, 0));
}

template <std::size_t KeyBytes>
[[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] void ctr_xor(
    const KeySchedule<KeyBytes>& enc_ks, __m128i tag, std::span<std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  __m128i ctr = load_ctr_base(tag);
  WipeGuard guard{ctr};
  __m128i inc1 = _mm_set_epi32(0, 0, 0, 1);
  __m128i inc2 = _mm_set_epi32(0, 0, 0, 2);
  __m128i inc3 = _mm_set_epi32(0, 0, 0, 3);
  __m128i inc4 = _mm_set_epi32(0, 0, 0, 4);

  std::size_t off = 0;
  while (off + 64 <= data.size()) {
    __m128i k0 = ctr;
    __m128i k1 = _mm_add_epi32(ctr, inc1);
    __m128i k2 = _mm_add_epi32(ctr, inc2);
    __m128i k3 = _mm_add_epi32(ctr, inc3);
    enc_ks.encrypt4(k0, k1, k2, k3);
    auto* p = reinterpret_cast<__m128i*>(data.data() + off);
    _mm_storeu_si128(p + 0, _mm_xor_si128(_mm_loadu_si128(p + 0), k0));
    _mm_storeu_si128(p + 1, _mm_xor_si128(_mm_loadu_si128(p + 1), k1));
    _mm_storeu_si128(p + 2, _mm_xor_si128(_mm_loadu_si128(p + 2), k2));
    _mm_storeu_si128(p + 3, _mm_xor_si128(_mm_loadu_si128(p + 3), k3));
    ctr = _mm_add_epi32(ctr, inc4);
    off += 64;
  }

  while (off + 16 <= data.size()) {
    __m128i ks = enc_ks.encrypt1(ctr);
    auto* p = reinterpret_cast<__m128i*>(data.data() + off);
    _mm_storeu_si128(p, _mm_xor_si128(_mm_loadu_si128(p), ks));
    ctr = _mm_add_epi32(ctr, inc1);
    off += 16;
  }

  if (off < data.size()) {
    std::array<std::byte, 16> ks_bytes{};
    WipeGuard guard_tail{ks_bytes};
    _mm_storeu_si128(reinterpret_cast<__m128i*>(ks_bytes.data()), enc_ks.encrypt1(ctr));
    for (std::size_t i = 0; i < data.size() - off; ++i) {
      data[off + i] ^= ks_bytes[i];
    }
  }
}

template <std::size_t KeyBytes, bool InPlace>
[[gnu::always_inline, gnu::target("aes,pclmul,sse4.1")]] bool decrypt_and_verify(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad,
    std::conditional_t<InPlace, std::span<std::byte>, std::span<const std::byte>> data,
    std::span<const std::byte, kTagBytes> tag) noexcept {
  KeySchedule<KeyBytes> kgk{};
  KeySchedule<KeyBytes> enc_ks{};
  Polyval pv{};
  __m128i auth_key{};
  std::array<std::byte, KeyBytes> enc_key{};
  __m128i ctr{};
  std::array<std::byte, kTagBytes> expected{};
  WipeGuard guard{kgk, enc_ks, pv, auth_key, enc_key, ctr, expected};

  kgk.init(key);
  derive_keys(kgk, nonce, auth_key, enc_key);
  enc_ks.init(enc_key);
  pv.init(auth_key);
  pv.update_padded(aad);

  __m128i tag_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(tag.data()));
  ctr = load_ctr_base(tag_vec);
  __m128i inc1 = _mm_set_epi32(0, 0, 0, 1);
  __m128i inc2 = _mm_set_epi32(0, 0, 0, 2);
  __m128i inc3 = _mm_set_epi32(0, 0, 0, 3);
  __m128i inc4 = _mm_set_epi32(0, 0, 0, 4);

  std::size_t off = 0;
  while (off + 64 <= data.size()) {
    __m128i k0 = ctr;
    __m128i k1 = _mm_add_epi32(ctr, inc1);
    __m128i k2 = _mm_add_epi32(ctr, inc2);
    __m128i k3 = _mm_add_epi32(ctr, inc3);
    enc_ks.encrypt4(k0, k1, k2, k3);
    if constexpr (InPlace) {
      auto* p = reinterpret_cast<__m128i*>(data.data() + off);
      __m128i p0 = _mm_xor_si128(_mm_loadu_si128(p + 0), k0);
      __m128i p1 = _mm_xor_si128(_mm_loadu_si128(p + 1), k1);
      __m128i p2 = _mm_xor_si128(_mm_loadu_si128(p + 2), k2);
      __m128i p3 = _mm_xor_si128(_mm_loadu_si128(p + 3), k3);
      _mm_storeu_si128(p + 0, p0);
      _mm_storeu_si128(p + 1, p1);
      _mm_storeu_si128(p + 2, p2);
      _mm_storeu_si128(p + 3, p3);
      pv.update4(p0, p1, p2, p3);
    } else {
      const auto* p = reinterpret_cast<const __m128i*>(data.data() + off);
      pv.update4(
          _mm_xor_si128(_mm_loadu_si128(p + 0), k0), _mm_xor_si128(_mm_loadu_si128(p + 1), k1),
          _mm_xor_si128(_mm_loadu_si128(p + 2), k2), _mm_xor_si128(_mm_loadu_si128(p + 3), k3));
    }

    ctr = _mm_add_epi32(ctr, inc4);
    off += 64;
  }

  while (off + 16 <= data.size()) {
    __m128i ks = enc_ks.encrypt1(ctr);
    if constexpr (InPlace) {
      auto* p = reinterpret_cast<__m128i*>(data.data() + off);
      __m128i pt = _mm_xor_si128(_mm_loadu_si128(p), ks);
      _mm_storeu_si128(p, pt);
      pv.update1(pt);
    } else {
      const auto* p = reinterpret_cast<const __m128i*>(data.data() + off);
      pv.update1(_mm_xor_si128(_mm_loadu_si128(p), ks));
    }

    ctr = _mm_add_epi32(ctr, inc1);
    off += 16;
  }

  if (off < data.size()) {
    std::array<std::byte, 16> ks_bytes{};
    std::array<std::byte, 16> pt{};
    WipeGuard guard_tail{ks_bytes, pt};
    _mm_storeu_si128(reinterpret_cast<__m128i*>(ks_bytes.data()), enc_ks.encrypt1(ctr));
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
[[gnu::noinline, gnu::target("aes,pclmul,sse4.1")]] void seal(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad, std::span<std::byte> data,
    std::span<std::byte, kTagBytes> tag_out) noexcept {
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

template <std::size_t KeyBytes>
[[gnu::noinline, gnu::target("aes,pclmul,sse4.1")]] bool verify_tag(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad, std::span<const std::byte> ciphertext,
    std::span<const std::byte, kTagBytes> tag) noexcept {
  return decrypt_and_verify<KeyBytes, false>(key, nonce, aad, ciphertext, tag);
}

template <std::size_t KeyBytes>
[[gnu::noinline, gnu::target("aes,pclmul,sse4.1")]] bool open(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad, std::span<std::byte> data,
    std::span<const std::byte, kTagBytes> tag) noexcept {
  return decrypt_and_verify<KeyBytes, true>(key, nonce, aad, data, tag);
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
}  // namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv::aesni
#endif
