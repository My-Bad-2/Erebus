module;

#ifdef __SSE2__
#include <immintrin.h>
#endif
#include <macros/compiler.h>

module erebus.entropy;

import std;
import erebus.base;
import :bitstream;
import :histogram;
import :huffman;
import :internal_simd;

#ifdef __SSE2__
namespace KLIB_NAMESPACE::entropy::detail::simd_ops {
[[gnu::noinline, gnu::target("avx2")]] void histogram_bytes_avx2(const std::byte* data,
                                                                 std::size_t len,
                                                                 HistogramStats& out) noexcept {
  out = HistogramStats{};
  out.total = len;
  if (len == 0) {
    out.is_uniform = true;
    return;
  }

  alignas(32) std::array<std::uint32_t, 256> b0{};
  alignas(32) std::array<std::uint32_t, 256> b1{};
  alignas(32) std::array<std::uint32_t, 256> b2{};
  alignas(32) std::array<std::uint32_t, 256> b3{};

  std::size_t i = 0;
  for (; i + 4 <= len; i += 4) {
    ++b0[std::to_integer<std::uint8_t>(data[i + 0])];
    ++b1[std::to_integer<std::uint8_t>(data[i + 1])];
    ++b2[std::to_integer<std::uint8_t>(data[i + 2])];
    ++b3[std::to_integer<std::uint8_t>(data[i + 3])];
  }

  for (; i < len; ++i) {
    ++b0[std::to_integer<std::uint8_t>(data[i])];
  }

  __m256i zero = _mm256_setzero_si256();
  for (std::size_t s = 0; s < 256; s += 8) {
    __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(b0.data() + s));
    __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(b1.data() + s));
    __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(b2.data() + s));
    __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(b3.data() + s));
    __m256i sum = _mm256_add_epi32(_mm256_add_epi32(v0, v1), _mm256_add_epi32(v2, v3));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out.counts.data() + s), sum);

    unsigned int nonzero_mask =
        static_cast<unsigned int>(_mm256_movemask_epi8(_mm256_cmpeq_epi32(sum, zero))) ^
        0xFFFFFFFFu;
    if (nonzero_mask == 0) {
      continue;
    }

    for (std::size_t k = 0; k < 8; ++k) {
      std::uint32_t c = out.counts[s + k];
      if (c == 0) {
        continue;
      }

      ++out.unique_symbols;
      out.max_symbol = static_cast<std::uint8_t>(s + k);
      if (c > out.max_count) {
        out.max_count = c;
      }
    }
  }

  out.is_uniform = (out.unique_symbols <= 1);
  _mm256_zeroupper();
}

[[nodiscard, gnu::noinline, gnu::target("avx2")]] bool is_uniform_bytes_avx2(
    const std::byte* data, std::size_t len) noexcept {
  if (len <= 1) {
    return true;
  }

  std::uint8_t b0 = std::to_integer<std::uint8_t>(data[0]);
  __m256i pat = _mm256_set1_epi8(static_cast<char>(b0));

  std::size_t i = 0;
  for (; i + 64 <= len; i += 64) {
    __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
    __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32));
    __m256i eq = _mm256_and_si256(_mm256_cmpeq_epi8(v0, pat), _mm256_cmpeq_epi8(v1, pat));
    if (static_cast<unsigned int>(_mm256_movemask_epi8(eq)) != 0xFFFFFFFFu) {
      _mm256_zeroupper();
      return false;
    }
  }

  for (; i + 32 <= len; i += 32) {
    __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
    if (static_cast<unsigned int>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v0, pat))) !=
        0xFFFFFFFFu) {
      _mm256_zeroupper();
      return false;
    }
  }

  _mm256_zeroupper();
  for (; i < len; ++i) {
    if (std::to_integer<std::uint8_t>(data[i]) != b0) {
      return false;
    }
  }

  return true;
}

[[gnu::noinline, gnu::target("avx2")]] void fill_huff_entries_avx2(DecodeEntry* dst,
                                                                   std::size_t count,
                                                                   DecodeEntry val) noexcept {
  std::uint16_t packed =
      static_cast<std::uint16_t>(val.symbol) | (static_cast<std::uint16_t>(val.num_bits) << 8);
  __m256i vec = _mm256_set1_epi16(static_cast<short>(packed));

  std::size_t i = 0;
  for (; i + 16 <= count; i += 16) {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), vec);
  }

  _mm256_zeroupper();
  for (; i < count; ++i) {
    dst[i] = val;
  }
}

[[gnu::noinline, gnu::target("avx2")]] void unpack_nibbles_avx2(const std::byte* src,
                                                                std::uint8_t* dst,
                                                                std::size_t num_weights) noexcept {
  __m256i mask0f = _mm256_set1_epi8(0x0F);
  std::size_t full_bytes = num_weights >> 1;
  std::size_t i = 0;

  for (; i + 32 <= full_bytes; i += 32) {
    __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
    __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), mask0f);
    __m256i lo = _mm256_and_si256(v, mask0f);
    __m256i p0 = _mm256_unpacklo_epi8(hi, lo);
    __m256i p1 = _mm256_unpackhi_epi8(hi, lo);
    // Reorder 128-bit lanes so bytes [0..15] precede [16..31].
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 2 * i),
                        _mm256_permute2x128_si256(p0, p1, 0x20));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 2 * i + 32),
                        _mm256_permute2x128_si256(p0, p1, 0x31));
  }

  _mm256_zeroupper();
  if (i < full_bytes) {
    unpack_nibbles_scalar(src + i, dst + 2 * i, num_weights - 2 * i);
  } else if ((num_weights & 1u) != 0) {
    dst[num_weights - 1] =
        static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(src[full_bytes]) >> 4);
  }
}

[[gnu::noinline, gnu::target("avx2")]] void pack_nibbles_avx2(const std::uint8_t* src,
                                                              std::byte* dst,
                                                              std::size_t num_weights) noexcept {
  __m256i mask_lo16 = _mm256_set1_epi16(0x00FF);
  __m256i mask_f0 = _mm256_set1_epi8(static_cast<char>(0xF0));
  __m256i mask_0f = _mm256_set1_epi8(0x0F);
  std::size_t full_bytes = num_weights >> 1;
  std::size_t i = 0;

  for (; i + 32 <= full_bytes; i += 32) {
    __m256i w0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + 2 * i));
    __m256i w1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + 2 * i + 32));
    __m256i hi =
        _mm256_packus_epi16(_mm256_and_si256(w0, mask_lo16), _mm256_and_si256(w1, mask_lo16));
    __m256i lo = _mm256_packus_epi16(_mm256_srli_epi16(w0, 8), _mm256_srli_epi16(w1, 8));
    __m256i packed = _mm256_or_si256(_mm256_and_si256(_mm256_slli_epi16(hi, 4), mask_f0),
                                     _mm256_and_si256(lo, mask_0f));
    // packus_epi16 interleaves 64-bit halves [0, 2, 1, 3]; permute back to linear order.
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                        _mm256_permute4x64_epi64(packed, 0xD8));
  }

  _mm256_zeroupper();
  if (i < full_bytes) {
    pack_nibbles_scalar(src + 2 * i, dst + i, num_weights - 2 * i);
  } else if ((num_weights & 1u) != 0) {
    std::uint8_t hi = static_cast<std::uint8_t>(src[num_weights - 1] & 0x0Fu);
    dst[full_bytes] = static_cast<std::byte>(hi << 4);
  }
}

// Pure integer BMI2 (shrx/shlx without clobbering rcx) Huffman fast loops.
// Uses zero YMM instructions, so no AVX-SSE transition penalty or zeroupper is needed.
[[nodiscard, gnu::noinline, gnu::target("bmi2")]] bool decode_huff_1x_bmi2(
    const DecodeEntry* entries, std::uint8_t max_bits, std::span<const std::byte> src,
    std::span<std::byte> dst) noexcept {
  if (max_bits == 0 || max_bits > huffman::MAX_BITS || src.empty() || src.back() == std::byte{0}) {
    return false;
  }

  bitstream::ReverseBitReader br{};
  std::size_t pos = 0;

  if (src.size() >= 8) {
    const std::byte* base = src.data();
    const std::byte* ptr = src.data() + src.size() - 8;
    std::uint8_t c =
        static_cast<std::uint8_t>(std::countl_zero(std::to_integer<std::uint8_t>(src.back())) + 1u);
    std::uint8_t shift = static_cast<std::uint8_t>(64u - max_bits);
    std::byte* out = dst.data();

    // 4 symbols consume at most 4 * 11 = 44 bits; reload stays strictly within [base, end).
    while (pos + 4 <= dst.size() && ptr >= base + 8) {
      ptr -= (c >> 3);
      c &= 7u;
      std::uint64_t b = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr, 8})
                        << c;

      DecodeEntry e0 = entries[b >> shift];
      b <<= e0.num_bits;
      c = static_cast<std::uint8_t>(c + e0.num_bits);

      DecodeEntry e1 = entries[b >> shift];
      b <<= e1.num_bits;
      c = static_cast<std::uint8_t>(c + e1.num_bits);

      DecodeEntry e2 = entries[b >> shift];
      b <<= e2.num_bits;
      c = static_cast<std::uint8_t>(c + e2.num_bits);

      DecodeEntry e3 = entries[b >> shift];
      b <<= e3.num_bits;
      c = static_cast<std::uint8_t>(c + e3.num_bits);

      std::uint32_t w = static_cast<std::uint32_t>(e0.symbol) |
                        (static_cast<std::uint32_t>(e1.symbol) << 8) |
                        (static_cast<std::uint32_t>(e2.symbol) << 16) |
                        (static_cast<std::uint32_t>(e3.symbol) << 24);
      KLIB_NAMESPACE::endian::store_le32(std::span<std::byte, 4>{out + pos, 4}, w);
      pos += 4;
    }

    br.init_from_window(base, ptr, c);
  } else if (!br.init(src)) {
    return false;
  }

  while (pos < dst.size()) {
    if (br.bits_in_buf() < max_bits) {
      br.refill_fast();
    }

    DecodeEntry e = entries[br.peek_bits_padded(max_bits)];
    if (e.num_bits == 0 || e.num_bits > br.bits_left()) {
      return false;
    }

    dst[pos++] = static_cast<std::byte>(e.symbol);
    if (!br.consume_bits(e.num_bits)) {
      return false;
    }
  }

  return br.bits_left() == 0;
}

[[nodiscard, gnu::noinline, gnu::target("bmi2")]] bool decode_huff_4x_bmi2(
    const DecodeEntry* entries, std::uint8_t max_bits,
    const std::array<std::span<const std::byte>, 4>& srcs,
    const std::array<std::span<std::byte>, 4>& dsts) noexcept {
  if (max_bits == 0 || max_bits > huffman::MAX_BITS) {
    return false;
  }

  bool all_wide = true;
  for (std::size_t k = 0; k < 4; ++k) {
    if (srcs[k].empty() || srcs[k].back() == std::byte{0}) {
      return false;
    }

    all_wide = all_wide && (srcs[k].size() >= 8);
  }

  std::array<bitstream::ReverseBitReader, 4> br{};
  std::size_t pos = 0;

  if (all_wide) {
    const std::byte* base0 = srcs[0].data();
    const std::byte* base1 = srcs[1].data();
    const std::byte* base2 = srcs[2].data();
    const std::byte* base3 = srcs[3].data();

    const std::byte* ptr0 = base0 + srcs[0].size() - 8;
    const std::byte* ptr1 = base1 + srcs[1].size() - 8;
    const std::byte* ptr2 = base2 + srcs[2].size() - 8;
    const std::byte* ptr3 = base3 + srcs[3].size() - 8;

    std::uint8_t c0 = static_cast<std::uint8_t>(
        std::countl_zero(std::to_integer<std::uint8_t>(srcs[0].back())) + 1u);
    std::uint8_t c1 = static_cast<std::uint8_t>(
        std::countl_zero(std::to_integer<std::uint8_t>(srcs[1].back())) + 1u);
    std::uint8_t c2 = static_cast<std::uint8_t>(
        std::countl_zero(std::to_integer<std::uint8_t>(srcs[2].back())) + 1u);
    std::uint8_t c3 = static_cast<std::uint8_t>(
        std::countl_zero(std::to_integer<std::uint8_t>(srcs[3].back())) + 1u);

    std::byte* out0 = dsts[0].data();
    std::byte* out1 = dsts[1].data();
    std::byte* out2 = dsts[2].data();
    std::byte* out3 = dsts[3].data();

    std::size_t min_len =
        std::min({dsts[0].size(), dsts[1].size(), dsts[2].size(), dsts[3].size()});
    std::uint8_t shift = static_cast<std::uint8_t>(64u - max_bits);

    // Interleave 4 symbols per stream between branchless window reloads for full 4-way ILP.
    while (pos + 4 <= min_len && ptr0 >= base0 + 8 && ptr1 >= base1 + 8 && ptr2 >= base2 + 8 &&
           ptr3 >= base3 + 8) {
      ptr0 -= (c0 >> 3);
      c0 &= 7u;
      ptr1 -= (c1 >> 3);
      c1 &= 7u;
      ptr2 -= (c2 >> 3);
      c2 &= 7u;
      ptr3 -= (c3 >> 3);
      c3 &= 7u;

      std::uint64_t b0 = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr0, 8})
                         << c0;
      std::uint64_t b1 = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr1, 8})
                         << c1;
      std::uint64_t b2 = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr2, 8})
                         << c2;
      std::uint64_t b3 = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr3, 8})
                         << c3;

      std::uint32_t w0 = 0;
      std::uint32_t w1 = 0;
      std::uint32_t w2 = 0;
      std::uint32_t w3 = 0;
      for (std::uint32_t s = 0; s < 4; ++s) {
        DecodeEntry e0 = entries[b0 >> shift];
        DecodeEntry e1 = entries[b1 >> shift];
        DecodeEntry e2 = entries[b2 >> shift];
        DecodeEntry e3 = entries[b3 >> shift];

        w0 |= static_cast<std::uint32_t>(e0.symbol) << (s * 8u);
        w1 |= static_cast<std::uint32_t>(e1.symbol) << (s * 8u);
        w2 |= static_cast<std::uint32_t>(e2.symbol) << (s * 8u);
        w3 |= static_cast<std::uint32_t>(e3.symbol) << (s * 8u);

        b0 <<= e0.num_bits;
        c0 = static_cast<std::uint8_t>(c0 + e0.num_bits);
        b1 <<= e1.num_bits;
        c1 = static_cast<std::uint8_t>(c1 + e1.num_bits);
        b2 <<= e2.num_bits;
        c2 = static_cast<std::uint8_t>(c2 + e2.num_bits);
        b3 <<= e3.num_bits;
        c3 = static_cast<std::uint8_t>(c3 + e3.num_bits);
      }

      KLIB_NAMESPACE::endian::store_le32(std::span<std::byte, 4>{out0 + pos, 4}, w0);
      KLIB_NAMESPACE::endian::store_le32(std::span<std::byte, 4>{out1 + pos, 4}, w1);
      KLIB_NAMESPACE::endian::store_le32(std::span<std::byte, 4>{out2 + pos, 4}, w2);
      KLIB_NAMESPACE::endian::store_le32(std::span<std::byte, 4>{out3 + pos, 4}, w3);
      pos += 4;
    }

    br[0].init_from_window(base0, ptr0, c0);
    br[1].init_from_window(base1, ptr1, c1);
    br[2].init_from_window(base2, ptr2, c2);
    br[3].init_from_window(base3, ptr3, c3);
  } else {
    for (std::size_t k = 0; k < 4; ++k) {
      if (!br[k].init(srcs[k])) {
        return false;
      }
    }
  }

  for (std::size_t k = 0; k < 4; ++k) {
    std::size_t p = pos;
    std::size_t len = dsts[k].size();
    while (p < len) {
      if (br[k].bits_in_buf() < max_bits) {
        br[k].refill_fast();
      }

      DecodeEntry e = entries[br[k].peek_bits_padded(max_bits)];
      if (e.num_bits == 0 || e.num_bits > br[k].bits_left()) {
        return false;
      }

      dsts[k][p++] = static_cast<std::byte>(e.symbol);
      if (!br[k].consume_bits(e.num_bits)) {
        return false;
      }
    }

    if (br[k].bits_left() != 0) {
      return false;
    }
  }

  return true;
}

[[nodiscard, gnu::noinline, gnu::target("bmi2")]] std::optional<std::size_t> encode_huff_1x_bmi2(
    const huffman::EncodeTable& enc, std::span<const std::byte> src,
    std::span<std::byte> dst) noexcept {
  const std::byte* in = src.data();
  std::byte* out = dst.data();
  std::size_t i = src.size();
  std::size_t out_pos = 0;
  std::uint64_t acc = 0;
  std::uint8_t bc = 0;

  // Batch 4 symbols (<= 44 bits + 7 carry = 51 bits < 64) per branchless store_le64 flush.
  while (i >= 4 && out_pos + 8 <= dst.size()) {
    std::uint8_t s0 = std::to_integer<std::uint8_t>(in[i - 1]);
    std::uint8_t s1 = std::to_integer<std::uint8_t>(in[i - 2]);
    std::uint8_t s2 = std::to_integer<std::uint8_t>(in[i - 3]);
    std::uint8_t s3 = std::to_integer<std::uint8_t>(in[i - 4]);

    std::uint8_t b0 = enc.bits[s0];
    std::uint8_t b1 = enc.bits[s1];
    std::uint8_t b2 = enc.bits[s2];
    std::uint8_t b3 = enc.bits[s3];
    if ((static_cast<std::uint32_t>(b0) * b1 * b2 * b3) == 0u) {
      return std::nullopt;
    }

    acc |= static_cast<std::uint64_t>(enc.code[s0]) << bc;
    bc = static_cast<std::uint8_t>(bc + b0);
    acc |= static_cast<std::uint64_t>(enc.code[s1]) << bc;
    bc = static_cast<std::uint8_t>(bc + b1);
    acc |= static_cast<std::uint64_t>(enc.code[s2]) << bc;
    bc = static_cast<std::uint8_t>(bc + b2);
    acc |= static_cast<std::uint64_t>(enc.code[s3]) << bc;
    bc = static_cast<std::uint8_t>(bc + b3);

    KLIB_NAMESPACE::endian::store_le64(std::span<std::byte, 8>{out + out_pos, 8}, acc);
    std::uint8_t nb = bc >> 3;
    out_pos += nb;
    acc >>= (nb << 3);
    bc &= 7u;
    i -= 4;
  }

  while (i > 0) {
    std::uint8_t s = std::to_integer<std::uint8_t>(in[--i]);
    std::uint8_t b = enc.bits[s];
    if (b == 0) {
      return std::nullopt;
    }

    acc |= static_cast<std::uint64_t>(enc.code[s]) << bc;
    bc = static_cast<std::uint8_t>(bc + b);
    while (bc >= 8) {
      if (out_pos >= dst.size()) {
        return std::nullopt;
      }

      out[out_pos++] = static_cast<std::byte>(acc & 0xFFu);
      acc >>= 8;
      bc = static_cast<std::uint8_t>(bc - 8);
    }
  }

  // RFC 8878 terminating sentinel '1' bit.
  acc |= std::uint64_t{1} << bc;
  bc = static_cast<std::uint8_t>(bc + 1);
  while (bc >= 8) {
    if (out_pos >= dst.size()) {
      return std::nullopt;
    }

    out[out_pos++] = static_cast<std::byte>(acc & 0xFFu);
    acc >>= 8;
    bc = static_cast<std::uint8_t>(bc - 8);
  }

  if (bc > 0) {
    if (out_pos >= dst.size()) {
      return std::nullopt;
    }

    out[out_pos++] = static_cast<std::byte>(acc & 0xFFu);
  }

  return out_pos;
}
}  // namespace KLIB_NAMESPACE::entropy::detail::simd_ops
#endif
