module;

#include <macros/compiler.h>

module erebus.entropy;

import std;
import erebus.base;
import erebus.libc;
import :bitstream;
import :histogram;
import :huffman;
import :internal_simd;

namespace KLIB_NAMESPACE::entropy::detail::simd_ops {
void histogram_bytes_scalar(const std::byte* data, std::size_t len, HistogramStats& out) noexcept {
  out = HistogramStats{};
  out.total = len;
  if (len == 0) {
    out.is_uniform = true;
    return;
  }

  // Four independent banks prevent store-to-load forwarding stalls on repeated bytes.
  std::array<std::uint32_t, 256> b0{};
  std::array<std::uint32_t, 256> b1{};
  std::array<std::uint32_t, 256> b2{};
  std::array<std::uint32_t, 256> b3{};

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

  for (std::size_t s = 0; s < 256; ++s) {
    std::uint32_t c = b0[s] + b1[s] + b2[s] + b3[s];
    out.counts[s] = c;
    if (c == 0) {
      continue;
    }

    ++out.unique_symbols;
    out.max_symbol = static_cast<std::uint8_t>(s);
    if (c > out.max_count) {
      out.max_count = c;
    }
  }

  out.is_uniform = (out.unique_symbols <= 1);
}

bool is_uniform_bytes_scalar(const std::byte* data, std::size_t len) noexcept {
  if (len <= 1) {
    return true;
  }

  std::uint8_t b0 = std::to_integer<std::uint8_t>(data[0]);
  std::uint64_t pat = static_cast<std::uint64_t>(b0) * 0x0101010101010101ULL;
  std::size_t i = 0;
  for (; i + 8 <= len; i += 8) {
    if (KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{data + i, 8}) != pat) {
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

void fill_huff_entries_scalar(DecodeEntry* dst, std::size_t count, DecodeEntry val) noexcept {
  std::uint16_t packed =
      static_cast<std::uint16_t>(val.symbol) | (static_cast<std::uint16_t>(val.num_bits) << 8);
  std::uint64_t rep = static_cast<std::uint64_t>(packed) * 0x0001000100010001ULL;

  std::size_t i = 0;
  for (; i + 4 <= count; i += 4) {
    std::memcpy(dst + i, &rep, 8);
  }

  for (; i < count; ++i) {
    dst[i] = val;
  }
}

void unpack_nibbles_scalar(const std::byte* src, std::uint8_t* dst,
                           std::size_t num_weights) noexcept {
  std::size_t full_bytes = num_weights >> 1;
  for (std::size_t i = 0; i < full_bytes; ++i) {
    std::uint8_t b = std::to_integer<std::uint8_t>(src[i]);
    dst[2 * i] = static_cast<std::uint8_t>(b >> 4);
    dst[2 * i + 1] = static_cast<std::uint8_t>(b & 0x0Fu);
  }

  if ((num_weights & 1u) != 0) {
    dst[num_weights - 1] =
        static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(src[full_bytes]) >> 4);
  }
}

void pack_nibbles_scalar(const std::uint8_t* src, std::byte* dst,
                         std::size_t num_weights) noexcept {
  std::size_t full_bytes = num_weights >> 1;
  for (std::size_t i = 0; i < full_bytes; ++i) {
    std::uint8_t hi = static_cast<std::uint8_t>(src[2 * i] & 0x0Fu);
    std::uint8_t lo = static_cast<std::uint8_t>(src[2 * i + 1] & 0x0Fu);
    dst[i] = static_cast<std::byte>((hi << 4) | lo);
  }

  if ((num_weights & 1u) != 0) {
    std::uint8_t hi = static_cast<std::uint8_t>(src[num_weights - 1] & 0x0Fu);
    dst[full_bytes] = static_cast<std::byte>(hi << 4);
  }
}

bool decode_huff_1x_scalar(const DecodeEntry* entries, std::uint8_t max_bits,
                           std::span<const std::byte> src, std::span<std::byte> dst) noexcept {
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

bool decode_huff_4x_scalar(const DecodeEntry* entries, std::uint8_t max_bits,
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

std::optional<std::size_t> encode_huff_1x_scalar(const huffman::EncodeTable& enc,
                                                 std::span<const std::byte> src,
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
