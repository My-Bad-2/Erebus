module;

#ifdef __SSE2__
#include <immintrin.h>
#endif
#include <macros/compiler.h>

module erebus.entropy;

import std;
import :histogram;
import :huffman;
import :internal_simd;

#ifdef __SSE2__
namespace KLIB_NAMESPACE::entropy::detail::simd_ops {
void histogram_bytes_sse2(const std::byte* data, std::size_t len, HistogramStats& out) noexcept {
  out = HistogramStats{};
  out.total = len;
  if (len == 0) {
    out.is_uniform = true;
    return;
  }

  alignas(16) std::array<std::uint32_t, 256> b0{};
  alignas(16) std::array<std::uint32_t, 256> b1{};
  alignas(16) std::array<std::uint32_t, 256> b2{};
  alignas(16) std::array<std::uint32_t, 256> b3{};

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

  // Vectorized 4-bank vertical reduction across all 256 bins.
  __m128i zero = _mm_setzero_si128();
  for (std::size_t s = 0; s < 256; s += 4) {
    __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i*>(b0.data() + s));
    __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i*>(b1.data() + s));
    __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i*>(b2.data() + s));
    __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i*>(b3.data() + s));
    __m128i sum = _mm_add_epi32(_mm_add_epi32(v0, v1), _mm_add_epi32(v2, v3));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out.counts.data() + s), sum);

    int nonzero_mask = _mm_movemask_epi8(_mm_cmpeq_epi32(sum, zero)) ^ 0xFFFF;
    if (nonzero_mask == 0) {
      continue;
    }

    for (std::size_t k = 0; k < 4; ++k) {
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
}

bool is_uniform_bytes_sse2(const std::byte* data, std::size_t len) noexcept {
  if (len <= 1) {
    return true;
  }

  std::uint8_t b0 = std::to_integer<std::uint8_t>(data[0]);
  __m128i pat = _mm_set1_epi8(static_cast<char>(b0));

  std::size_t i = 0;
  for (; i + 32 <= len; i += 32) {
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
    __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 16));
    __m128i cmp0 = _mm_cmpeq_epi8(v0, pat);
    __m128i cmp1 = _mm_cmpeq_epi8(v1, pat);
    if (_mm_movemask_epi8(_mm_and_si128(cmp0, cmp1)) != 0xFFFF) {
      return false;
    }
  }

  for (; i + 16 <= len; i += 16) {
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(v0, pat)) != 0xFFFF) {
      return false;
    }
  }

  for (; i < len; ++i) {
    if (std::to_integer<std::uint8_t>(data[i]) != b0) {
      return false;
    }
  }

  return true;
}

void fill_huff_entries_sse2(DecodeEntry* dst, std::size_t count, DecodeEntry val) noexcept {
  std::uint16_t packed =
      static_cast<std::uint16_t>(val.symbol) | (static_cast<std::uint16_t>(val.num_bits) << 8);
  __m128i vec = _mm_set1_epi16(static_cast<short>(packed));

  std::size_t i = 0;
  for (; i + 8 <= count; i += 8) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), vec);
  }

  for (; i < count; ++i) {
    dst[i] = val;
  }
}

void unpack_nibbles_sse2(const std::byte* src, std::uint8_t* dst,
                         std::size_t num_weights) noexcept {
  __m128i mask0f = _mm_set1_epi8(0x0F);
  std::size_t full_bytes = num_weights >> 1;
  std::size_t i = 0;

  for (; i + 16 <= full_bytes; i += 16) {
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
    __m128i hi = _mm_and_si128(_mm_srli_epi16(v, 4), mask0f);
    __m128i lo = _mm_and_si128(v, mask0f);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 2 * i), _mm_unpacklo_epi8(hi, lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 2 * i + 16), _mm_unpackhi_epi8(hi, lo));
  }

  if (i < full_bytes) {
    unpack_nibbles_scalar(src + i, dst + 2 * i, num_weights - 2 * i);
  } else if ((num_weights & 1u) != 0) {
    dst[num_weights - 1] =
        static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(src[full_bytes]) >> 4);
  }
}

void pack_nibbles_sse2(const std::uint8_t* src, std::byte* dst, std::size_t num_weights) noexcept {
  __m128i mask_lo16 = _mm_set1_epi16(0x00FF);
  __m128i mask_f0 = _mm_set1_epi8(static_cast<char>(0xF0));
  __m128i mask_0f = _mm_set1_epi8(0x0F);
  std::size_t full_bytes = num_weights >> 1;
  std::size_t i = 0;

  for (; i + 16 <= full_bytes; i += 16) {
    __m128i w0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 2 * i));
    __m128i w1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 2 * i + 16));
    __m128i hi = _mm_packus_epi16(_mm_and_si128(w0, mask_lo16), _mm_and_si128(w1, mask_lo16));
    __m128i lo = _mm_packus_epi16(_mm_srli_epi16(w0, 8), _mm_srli_epi16(w1, 8));
    __m128i packed =
        _mm_or_si128(_mm_and_si128(_mm_slli_epi16(hi, 4), mask_f0), _mm_and_si128(lo, mask_0f));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), packed);
  }

  if (i < full_bytes) {
    pack_nibbles_scalar(src + 2 * i, dst + i, num_weights - 2 * i);
  } else if ((num_weights & 1u) != 0) {
    std::uint8_t hi = static_cast<std::uint8_t>(src[num_weights - 1] & 0x0Fu);
    dst[full_bytes] = static_cast<std::byte>(hi << 4);
  }
}
}  // namespace KLIB_NAMESPACE::entropy::detail::simd_ops
#endif
