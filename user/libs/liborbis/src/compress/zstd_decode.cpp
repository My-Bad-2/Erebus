module erebus.orbis;

import std;
import erebus.base;
import erebus.entropy;
import erebus.hash;
import erebus.libc;
import :zstd;
import :internal_zstd;

namespace orbis::zstd {
namespace {
using namespace detail;
namespace ent = ulib::entropy;
using ent::bitstream::ReverseBitReader;
using ent::fse::DecodeTable;
using ent::fse::read_ncount_header;
using HuffDecodeTable = ent::huffman::DecodeTable;

struct FrameHeader {
  std::size_t header_bytes = 0;
  std::uint64_t window_size = 0;
  std::size_t block_max_size = 0;
  std::optional<std::uint64_t> fcs{};
  bool content_checksum = false;
};

[[nodiscard]] std::optional<FrameHeader> parse_frame_header(std::span<const std::byte> src,
                                                            std::size_t dst_cap) noexcept {
  if (src.size() < 5 || ulib::endian::load_le32(src.first<4>()) != FRAME_MAGIC) {
    return std::nullopt;
  }

  std::size_t pos = 4;
  std::uint8_t fhd = std::to_integer<std::uint8_t>(src[pos++]);
  if ((fhd & 0x18u) != 0) {
    // Bits 3 and 4 are reserved in RFC 8878 (bit 4 must be 0, bit 3 unused and must be 0).
    return std::nullopt;
  }

  FrameHeader fh{};
  std::uint8_t fcs_flag = static_cast<std::uint8_t>((fhd >> 6) & 3u);
  bool single_segment = (fhd & 0x20u) != 0;
  fh.content_checksum = (fhd & 0x04u) != 0;
  std::uint8_t dict_id_flag = static_cast<std::uint8_t>(fhd & 3u);

  if (!single_segment) {
    if (pos >= src.size()) {
      return std::nullopt;
    }

    std::uint8_t wd = std::to_integer<std::uint8_t>(src[pos++]);
    std::uint8_t exponent = wd >> 3;
    std::uint8_t mantissa = wd & 7u;
    if (exponent > 13) {
      return std::nullopt;
    }

    std::uint64_t base = 1ULL << (10u + exponent);
    fh.window_size = base + (base >> 3) * mantissa;
    if (fh.window_size > MAX_WINDOW_SIZE) {
      return std::nullopt;
    }
  }

  constexpr std::array<std::size_t, 4> DICT_SIZES = {0, 1, 2, 4};
  std::size_t dict_bytes = DICT_SIZES[dict_id_flag];
  if (pos + dict_bytes > src.size()) {
    return std::nullopt;
  }

  for (std::size_t i = 0; i < dict_bytes; ++i) {
    if (src[pos + i] != std::byte{0}) {
      return std::nullopt;
    }
  }

  pos += dict_bytes;

  if (fcs_flag == 0) {
    if (single_segment) {
      if (pos >= src.size()) {
        return std::nullopt;
      }

      fh.fcs = static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(src[pos++]));
    }
  } else if (fcs_flag == 1) {
    if (pos + 2 > src.size()) {
      return std::nullopt;
    }

    fh.fcs =
        static_cast<std::uint64_t>(ulib::endian::load_le16(src.subspan(pos).first<2>())) + 256ULL;
    pos += 2;
  } else if (fcs_flag == 2) {
    if (pos + 4 > src.size()) {
      return std::nullopt;
    }

    fh.fcs = static_cast<std::uint64_t>(ulib::endian::load_le32(src.subspan(pos).first<4>()));
    pos += 4;
  } else {
    if (pos + 8 > src.size()) {
      return std::nullopt;
    }

    fh.fcs = ulib::endian::load_le64(src.subspan(pos).first<8>());
    pos += 8;
  }

  if (fh.fcs && *fh.fcs > dst_cap) {
    return std::nullopt;
  }

  if (single_segment) {
    fh.window_size = fh.fcs.value_or(dst_cap);
    if (fh.window_size > MAX_WINDOW_SIZE) {
      return std::nullopt;
    }
  }

  fh.header_bytes = pos;
  fh.block_max_size =
      static_cast<std::size_t>(std::min<std::uint64_t>(fh.window_size, MAX_BLOCK_SIZE));
  return fh;
}

struct LitHeader {
  std::uint8_t ltype = 0;
  std::size_t header_bytes = 0;
  std::size_t lit_len = 0;
  std::size_t comp_len = 0;
  bool four_streams = false;
};

[[nodiscard]] std::optional<LitHeader> parse_lit_header(std::span<const std::byte> blk) noexcept {
  if (blk.empty()) {
    return std::nullopt;
  }

  std::uint8_t lhdr0 = std::to_integer<std::uint8_t>(blk[0]);
  LitHeader lh{};
  lh.ltype = lhdr0 & 3u;
  std::uint8_t lfmt = static_cast<std::uint8_t>((lhdr0 >> 2) & 3u);

  if (lh.ltype == 0 || lh.ltype == 1) {
    if (lfmt == 0 || lfmt == 2) {
      lh.lit_len = static_cast<std::size_t>(lhdr0 >> 3);
      lh.header_bytes = 1;
    } else if (lfmt == 1) {
      if (blk.size() < 2) return std::nullopt;
      lh.lit_len = static_cast<std::size_t>(ulib::endian::load_le16(blk.first<2>()) >> 4);
      lh.header_bytes = 2;
    } else {
      if (blk.size() < 3) return std::nullopt;
      lh.lit_len = static_cast<std::size_t>(ulib::endian::load_le24(blk.first<3>()) >> 4);
      lh.header_bytes = 3;
    }

    return lh;
  }

  if (lfmt == 0 || lfmt == 1) {
    if (blk.size() < 3) return std::nullopt;
    std::uint32_t v = ulib::endian::load_le24(blk.first<3>());
    lh.lit_len = (v >> 4) & 0x3FFu;
    lh.comp_len = (v >> 14) & 0x3FFu;
    lh.four_streams = (lfmt == 1);
    lh.header_bytes = 3;
    return lh;
  }

  if (lfmt == 2) {
    if (blk.size() < 4) return std::nullopt;
    std::uint32_t v = ulib::endian::load_le32(blk.first<4>());
    lh.lit_len = (v >> 4) & 0x3FFFu;
    lh.comp_len = (v >> 18) & 0x3FFFu;
    lh.four_streams = true;
    lh.header_bytes = 4;
    return lh;
  }

  if (blk.size() < 5) {
    return std::nullopt;
  }

  std::uint64_t v = static_cast<std::uint64_t>(ulib::endian::load_le32(blk.first<4>())) |
                    (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(blk[4])) << 32);
  lh.lit_len = static_cast<std::size_t>((v >> 4) & 0x3FFFFULL);
  lh.comp_len = static_cast<std::size_t>((v >> 22) & 0x3FFFFULL);
  lh.four_streams = true;
  lh.header_bytes = 5;
  return lh;
}

[[nodiscard]] bool decode_literals(const LitHeader& lh, std::span<const std::byte> blk,
                                   std::size_t& bp, std::span<std::byte> lit_dst,
                                   HuffDecodeTable& huff) noexcept {
  bp = lh.header_bytes;

  if (lh.ltype == 0) {
    if (lh.lit_len > blk.size() - bp) {
      return false;
    }

    if (lh.lit_len > 0) {
      std::memcpy(lit_dst.data(), blk.data() + bp, lh.lit_len);
    }

    bp += lh.lit_len;
    return true;
  }

  if (lh.ltype == 1) {
    if (bp >= blk.size()) {
      return false;
    }

    if (lh.lit_len > 0) {
      std::memset(lit_dst.data(), std::to_integer<int>(blk[bp]), lh.lit_len);
    }

    bp += 1;
    return true;
  }

  if (lh.comp_len > blk.size() - bp) {
    return false;
  }

  auto cspan = blk.subspan(bp, lh.comp_len);
  bp += lh.comp_len;

  std::size_t stream_off = 0;
  if (lh.ltype == 2) {
    auto hbytes = huff.read_header(cspan);
    if (!hbytes || *hbytes > cspan.size()) {
      return false;
    }

    stream_off = *hbytes;
  } else if (!huff.valid) {
    return false;
  }

  auto streams = cspan.subspan(stream_off);
  if (!lh.four_streams) {
    return huff.decode_1x(streams, lit_dst);
  }

  return huff.decode_4x(streams, lit_dst);
}

[[nodiscard]] std::optional<std::size_t> decode_seq_count(std::span<const std::byte> blk,
                                                          std::size_t& bp) noexcept {
  if (bp >= blk.size()) {
    return std::nullopt;
  }

  std::uint8_t seq0 = std::to_integer<std::uint8_t>(blk[bp++]);
  if (seq0 == 0) {
    return 0;
  }

  if (seq0 < 128) {
    return seq0;
  }

  if (seq0 < 255) {
    if (bp >= blk.size()) {
      return std::nullopt;
    }

    return (static_cast<std::size_t>(seq0 - 128) << 8) + std::to_integer<std::uint8_t>(blk[bp++]);
  }

  if (bp + 2 > blk.size()) {
    return std::nullopt;
  }

  std::size_t n =
      static_cast<std::size_t>(ulib::endian::load_le16(blk.subspan(bp).first<2>())) + 0x7F00u;
  bp += 2;
  return n;
}

template <std::uint8_t MaxLog>
[[nodiscard]] bool load_seq_table(std::uint8_t mode, std::span<const std::byte> blk,
                                  std::size_t& bp, const DecodeTable<MaxLog>& predefined,
                                  std::uint8_t max_sym, DecodeTable<MaxLog>& custom_tbl,
                                  const DecodeTable<MaxLog>*& active_ptr) noexcept {
  if (mode == 0) {
    // Zero-copy reuse of compile-time predefined table.
    active_ptr = &predefined;
    return true;
  }

  if (mode == 1) {
    if (bp >= blk.size()) {
      return false;
    }

    std::uint8_t sym = std::to_integer<std::uint8_t>(blk[bp++]);
    if (sym > max_sym) {
      return false;
    }

    custom_tbl.set_rle(sym);
    active_ptr = &custom_tbl;
    return true;
  }

  if (mode == 2) {
    auto used = read_ncount_header<MaxLog>(blk.subspan(bp), max_sym, custom_tbl);
    if (!used) {
      return false;
    }

    bp += *used;
    active_ptr = &custom_tbl;
    return true;
  }

  return active_ptr != nullptr && active_ptr->valid;
}

void fast_match_copy(std::byte* dst, std::size_t out_pos, std::size_t offset,
                     std::size_t ml) noexcept {
  if (offset == 1) {
    std::memset(dst + out_pos, std::to_integer<int>(dst[out_pos - 1]), ml);
    return;
  }

  if (offset >= ml) {
    std::memcpy(dst + out_pos, dst + (out_pos - offset), ml);
    return;
  }

  if (offset >= 8) {
    // Seed the first `offset` bytes from the history window, then double forward from out_pos
    // so every memcpy is strictly non-overlapping and preserves the exact periodic pattern.
    std::memcpy(dst + out_pos, dst + (out_pos - offset), offset);
    std::size_t copied = offset;
    while (copied < ml) {
      std::size_t chunk = std::min(copied, ml - copied);
      std::memcpy(dst + out_pos + copied, dst + out_pos, chunk);
      copied += chunk;
    }

    return;
  }

  std::size_t match_pos = out_pos - offset;
  for (std::size_t k = 0; k < ml; ++k) {
    dst[out_pos + k] = dst[match_pos + k];
  }
}
}  // namespace

std::optional<std::size_t> decompress_block(std::span<const std::byte> src,
                                            std::span<std::byte> dst) noexcept {
  auto fh = parse_frame_header(src, dst.size());
  if (!fh) {
    return std::nullopt;
  }

  const std::size_t out_limit = fh->fcs ? static_cast<std::size_t>(*fh->fcs) : dst.size();
  std::size_t pos = fh->header_bytes;
  std::size_t out_pos = 0;
  std::span<std::byte> active_lit_dst{};

  auto fail_wipe = [&]() noexcept -> std::optional<std::size_t> {
    if (out_pos > 0) {
      std::memset(dst.data(), 0, out_pos);
    }

    if (!active_lit_dst.empty()) {
      std::memset(active_lit_dst.data(), 0, active_lit_dst.size());
    }

    return std::nullopt;
  };

  HuffDecodeTable huff{};
  DecodeTable<LL_MAX_LOG> ll_custom{};
  DecodeTable<OF_MAX_LOG> of_custom{};
  DecodeTable<ML_MAX_LOG> ml_custom{};
  const DecodeTable<LL_MAX_LOG>* ll_tbl = nullptr;
  const DecodeTable<OF_MAX_LOG>* of_tbl = nullptr;
  const DecodeTable<ML_MAX_LOG>* ml_tbl = nullptr;
  std::array<std::uint32_t, 3> rep = {1, 4, 8};

  bool last_block = false;
  while (!last_block) {
    if (pos + 3 > src.size()) {
      return fail_wipe();
    }

    std::uint32_t bh = ulib::endian::load_le24(src.subspan(pos).first<3>());
    pos += 3;

    last_block = (bh & 1u) != 0;
    std::uint8_t btype = static_cast<std::uint8_t>((bh >> 1) & 3u);
    std::size_t bsize = static_cast<std::size_t>(bh >> 3);

    if (btype == 3 || bsize > fh->block_max_size) {
      return fail_wipe();
    }

    if (btype == 0) {
      if (bsize > src.size() - pos || bsize > out_limit - out_pos) {
        return fail_wipe();
      }

      if (bsize > 0) {
        std::memcpy(dst.data() + out_pos, src.data() + pos, bsize);
      }

      pos += bsize;
      out_pos += bsize;
      continue;
    }

    if (btype == 1) {
      if (pos >= src.size() || bsize > out_limit - out_pos) {
        return fail_wipe();
      }

      std::byte val = src[pos++];
      if (bsize > 0) {
        std::memset(dst.data() + out_pos, std::to_integer<int>(val), bsize);
      }

      out_pos += bsize;
      continue;
    }

    if (bsize == 0 || bsize > src.size() - pos) {
      return fail_wipe();
    }

    auto blk = src.subspan(pos, bsize);
    pos += bsize;

    auto lh = parse_lit_header(blk);
    if (!lh || lh->lit_len > fh->block_max_size || lh->lit_len > out_limit - out_pos) {
      return fail_wipe();
    }

    // Place decoded literals at the tail of [0, out_limit) so they never overlap the write cursor
    // and never touch bytes past out_limit.
    std::span<std::byte> lit_dst = dst.subspan(out_limit - lh->lit_len, lh->lit_len);
    active_lit_dst = lit_dst;

    std::size_t bp = 0;
    if (!decode_literals(*lh, blk, bp, lit_dst, huff)) {
      return fail_wipe();
    }

    auto num_seq_opt = decode_seq_count(blk, bp);
    if (!num_seq_opt) {
      return fail_wipe();
    }

    std::size_t num_seq = *num_seq_opt;
    if (num_seq == 0) {
      if (bp != blk.size()) {
        return fail_wipe();
      }

      if (lh->lit_len > 0) {
        std::memmove(dst.data() + out_pos, lit_dst.data(), lh->lit_len);
        out_pos += lh->lit_len;
      }

      active_lit_dst = {};
      continue;
    }

    if (bp >= blk.size()) {
      return fail_wipe();
    }

    std::uint8_t modes = std::to_integer<std::uint8_t>(blk[bp++]);
    if ((modes & 3u) != 0) {
      return fail_wipe();
    }

    if (!load_seq_table((modes >> 6) & 3u, blk, bp, PREDEFINED_LL_DECODE, 35, ll_custom, ll_tbl) ||
        !load_seq_table((modes >> 4) & 3u, blk, bp, PREDEFINED_OF_DECODE, 31, of_custom, of_tbl) ||
        !load_seq_table((modes >> 2) & 3u, blk, bp, PREDEFINED_ML_DECODE, 52, ml_custom, ml_tbl)) {
      return fail_wipe();
    }

    ReverseBitReader sbr{};
    if (!sbr.init(blk.subspan(bp))) {
      return fail_wipe();
    }

    std::uint32_t ll_state = 0;
    std::uint32_t of_state = 0;
    std::uint32_t ml_state = 0;
    if (!sbr.read_bits(ll_tbl->accuracy_log, ll_state) ||
        !sbr.read_bits(of_tbl->accuracy_log, of_state) ||
        !sbr.read_bits(ml_tbl->accuracy_log, ml_state)) {
      return fail_wipe();
    }

    std::size_t lit_pos = 0;
    std::size_t block_out = 0;
    for (std::size_t s = 0; s < num_seq; ++s) {
      const auto& lle = ll_tbl->entries[ll_state];
      const auto& ofe = of_tbl->entries[of_state];
      const auto& mle = ml_tbl->entries[ml_state];
      if (lle.symbol >= LL_BASELINE.size() || mle.symbol >= ML_BASELINE.size() || ofe.symbol > 31) {
        return fail_wipe();
      }

      std::uint32_t of_extra = 0;
      std::uint32_t ml_extra = 0;
      std::uint32_t ll_extra = 0;
      if (!sbr.read_bits(ofe.symbol, of_extra) || !sbr.read_bits(ML_BITS[mle.symbol], ml_extra) ||
          !sbr.read_bits(LL_BITS[lle.symbol], ll_extra)) {
        return fail_wipe();
      }

      std::uint32_t ll = LL_BASELINE[lle.symbol] + ll_extra;
      std::uint32_t ml = ML_BASELINE[mle.symbol] + ml_extra;
      std::uint32_t offset_val = (1u << ofe.symbol) + of_extra;

      if (s + 1 < num_seq) {
        std::uint32_t ll_b = 0;
        std::uint32_t ml_b = 0;
        std::uint32_t of_b = 0;
        if (!sbr.read_bits(lle.num_bits, ll_b) || !sbr.read_bits(mle.num_bits, ml_b) ||
            !sbr.read_bits(ofe.num_bits, of_b)) {
          return fail_wipe();
        }

        ll_state = lle.baseline + ll_b;
        ml_state = mle.baseline + ml_b;
        of_state = ofe.baseline + of_b;
      }

      std::uint32_t offset = 0;
      if (offset_val > 3) {
        offset = offset_val - 3;
        rep[2] = rep[1];
        rep[1] = rep[0];
        rep[0] = offset;
      } else {
        std::uint32_t idx = (offset_val - 1u) + (ll == 0 ? 1u : 0u);
        if (idx == 0) {
          offset = rep[0];
        } else {
          offset = (idx == 3) ? (rep[0] - 1u) : rep[idx];
          if (offset == 0) {
            return fail_wipe();
          }

          if (idx == 1) {
            rep[1] = rep[0];
          } else {
            rep[2] = rep[1];
            rep[1] = rep[0];
          }

          rep[0] = offset;
        }
      }

      if (ll > lh->lit_len - lit_pos) {
        return fail_wipe();
      }

      std::size_t rem_lits_after = lh->lit_len - (lit_pos + ll);
      std::size_t max_blk_rem = fh->block_max_size - block_out;
      std::size_t max_out_rem = out_limit - out_pos;
      std::size_t seq_out = static_cast<std::size_t>(ll) + static_cast<std::size_t>(ml);
      if (seq_out > max_out_rem || rem_lits_after > max_out_rem - seq_out ||
          seq_out > max_blk_rem || rem_lits_after > max_blk_rem - seq_out) {
        return fail_wipe();
      }

      if (ll > 0) {
        std::memmove(dst.data() + out_pos, lit_dst.data() + lit_pos, ll);
        out_pos += ll;
        lit_pos += ll;
        block_out += ll;
      }

      if (offset == 0 || offset > out_pos || offset > fh->window_size) {
        return fail_wipe();
      }

      fast_match_copy(dst.data(), out_pos, offset, ml);
      out_pos += ml;
      block_out += ml;
    }

    if (sbr.bits_left() != 0) {
      return fail_wipe();
    }

    std::size_t tail_lits = lh->lit_len - lit_pos;
    if (tail_lits > 0) {
      if (tail_lits > out_limit - out_pos || tail_lits > fh->block_max_size - block_out) {
        return fail_wipe();
      }

      std::memmove(dst.data() + out_pos, lit_dst.data() + lit_pos, tail_lits);
      out_pos += tail_lits;
    }

    active_lit_dst = {};
  }

  if (fh->content_checksum) {
    if (src.size() - pos < 4) {
      return fail_wipe();
    }

    std::uint32_t expected = ulib::endian::load_le32(src.subspan(pos).first<4>());
    pos += 4;
    if (static_cast<std::uint32_t>(ulib::hash::xxh64(dst.first(out_pos)) & 0xFFFFFFFFULL) !=
        expected) {
      return fail_wipe();
    }
  }

  if (pos != src.size() || (fh->fcs && out_pos != *fh->fcs)) {
    return fail_wipe();
  }

  return out_pos;
}
}  // namespace orbis::zstd