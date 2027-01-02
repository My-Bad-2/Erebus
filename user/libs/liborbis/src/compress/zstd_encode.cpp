module erebus.orbis;

import std;
import erebus.base;
import erebus.crypto;
import erebus.entropy;
import erebus.hash;
import erebus.libc;
import :zstd;
import :internal_zstd;

namespace orbis::zstd {
namespace {
using namespace detail;
namespace ent = ulib::entropy;
using ent::bitstream::ForwardBitWriter;

[[nodiscard]] std::size_t match_length_fast(const std::byte* data, std::size_t ip, std::size_t ref,
                                            std::size_t size) noexcept {
  std::size_t len = 4;
  while (ip + len + 8 <= size) {
    std::uint64_t a = ulib::endian::load_le64(std::span<const std::byte, 8>{data + ip + len, 8});
    std::uint64_t b = ulib::endian::load_le64(std::span<const std::byte, 8>{data + ref + len, 8});
    std::uint64_t diff = a ^ b;
    if (diff != 0) {
      return len + (static_cast<std::size_t>(std::countr_zero(diff)) >> 3);
    }

    len += 8;
  }

  while (ip + len < size && data[ip + len] == data[ref + len]) {
    ++len;
  }

  return len;
}

[[nodiscard]] bool write_frame_header(std::size_t src_size, bool emit_checksum,
                                      std::span<std::byte> dst, std::size_t& out_pos) noexcept {
  std::uint8_t csum_bit = emit_checksum ? 0x04u : 0x00u;
  std::size_t fcs_bytes = (src_size < 256) ? 1 : (src_size < 65536 + 256 ? 2 : 4);
  if (dst.size() < 5 + fcs_bytes) {
    return false;
  }

  ulib::endian::store_le32(dst.first<4>(), FRAME_MAGIC);
  out_pos = 4;

  if (src_size < 256) {
    dst[out_pos++] = static_cast<std::byte>(0x20u | csum_bit);
    dst[out_pos++] = static_cast<std::byte>(src_size);
  } else if (src_size < 65536 + 256) {
    dst[out_pos++] = static_cast<std::byte>(0x60u | csum_bit);
    ulib::endian::store_le16(dst.subspan(out_pos).first<2>(),
                             static_cast<std::uint16_t>(src_size - 256));
    out_pos += 2;
  } else {
    dst[out_pos++] = static_cast<std::byte>(0xA0u | csum_bit);
    ulib::endian::store_le32(dst.subspan(out_pos).first<4>(), static_cast<std::uint32_t>(src_size));
    out_pos += 4;
  }

  return true;
}

[[nodiscard]] bool try_encode_rle_literals(std::span<const std::byte> lits,
                                           std::span<std::byte> payload, std::size_t& pp) noexcept {
  if (lits.size() < 2 || !ent::histogram::is_uniform_bytes(lits)) {
    return false;
  }

  if (lits.size() < 32 && pp + 2 <= payload.size()) {
    payload[pp++] = static_cast<std::byte>(1u | (lits.size() << 3));
    payload[pp++] = lits[0];
    return true;
  }

  if (lits.size() < 4096 && pp + 3 <= payload.size()) {
    ulib::endian::store_le16(payload.subspan(pp).first<2>(),
                             static_cast<std::uint16_t>(1u | (1u << 2) | (lits.size() << 4)));
    pp += 2;
    payload[pp++] = lits[0];
    return true;
  }

  if (pp + 4 <= payload.size()) {
    ulib::endian::store_le24(payload.subspan(pp).first<3>(),
                             static_cast<std::uint32_t>(1u | (3u << 2) | (lits.size() << 4)));
    pp += 3;
    payload[pp++] = lits[0];
    return true;
  }

  return false;
}

[[nodiscard]] bool try_encode_huff_literals(std::span<const std::byte> lits,
                                            std::span<std::byte> payload,
                                            std::size_t& pp) noexcept {
  if (lits.size() < 32) {
    return false;
  }

  ent::huffman::EncodeTable huff{};
  if (!huff.build_from_data(lits)) {
    return false;
  }

  bool use_4 = (lits.size() >= 1024);
  std::size_t lh_bytes = use_4 ? 4 : 3;
  std::size_t raw_hdr_bytes = (lits.size() < 32) ? 1 : (lits.size() < 4096 ? 2 : 3);
  if (pp + lh_bytes + 2 >= payload.size()) {
    return false;
  }

  auto wh_bytes = huff.write_header(payload.subspan(pp + lh_bytes));
  if (!wh_bytes) {
    return false;
  }

  std::size_t stream_start = pp + lh_bytes + *wh_bytes;
  if (stream_start >= payload.size()) {
    return false;
  }

  auto stream_dst = payload.subspan(stream_start);
  auto comp_stream_len =
      use_4 ? huff.encode_4x(lits, stream_dst) : huff.encode_1x(lits, stream_dst);
  if (!comp_stream_len) {
    return false;
  }

  std::size_t total_comp = *wh_bytes + *comp_stream_len;
  if (total_comp + lh_bytes >= raw_hdr_bytes + lits.size()) {
    return false;
  }

  if (lh_bytes == 3 && total_comp < 1024) {
    ulib::endian::store_le24(payload.subspan(pp).first<3>(),
                             2u | (static_cast<std::uint32_t>(lits.size()) << 4) |
                                 (static_cast<std::uint32_t>(total_comp) << 14));
    pp += 3 + total_comp;
    return true;
  }

  if (lh_bytes == 4 && total_comp < 16384) {
    ulib::endian::store_le32(payload.subspan(pp).first<4>(),
                             2u | (2u << 2) | (static_cast<std::uint32_t>(lits.size()) << 4) |
                                 (static_cast<std::uint32_t>(total_comp) << 18));
    pp += 4 + total_comp;
    return true;
  }

  return false;
}

[[nodiscard]] bool encode_raw_literals(std::span<const std::byte> lits,
                                       std::span<std::byte> payload, std::size_t& pp) noexcept {
  if (lits.size() < 32) {
    if (pp + 1 + lits.size() > payload.size()) return false;
    payload[pp++] = static_cast<std::byte>(lits.size() << 3);
  } else if (lits.size() < 4096) {
    if (pp + 2 + lits.size() > payload.size()) return false;
    ulib::endian::store_le16(payload.subspan(pp).first<2>(),
                             static_cast<std::uint16_t>((1u << 2) | (lits.size() << 4)));
    pp += 2;
  } else {
    if (pp + 3 + lits.size() > payload.size()) return false;
    ulib::endian::store_le24(payload.subspan(pp).first<3>(),
                             static_cast<std::uint32_t>((3u << 2) | (lits.size() << 4)));
    pp += 3;
  }

  if (!lits.empty()) {
    std::memcpy(payload.data() + pp, lits.data(), lits.size());
    pp += lits.size();
  }

  return true;
}

struct Seq {
  std::uint16_t ll = 0;
  std::uint16_t ml = 0;
  std::uint32_t offset_val = 0;
};

[[nodiscard]] bool encode_sequences(std::span<const Seq> seqs, std::span<std::byte> payload,
                                    std::size_t& pp) noexcept {
  if (seqs.empty()) {
    if (pp >= payload.size()) return false;
    payload[pp++] = std::byte{0};
    return true;
  }

  if (seqs.size() < 128) {
    if (pp + 2 > payload.size()) return false;
    payload[pp++] = static_cast<std::byte>(seqs.size());
  } else {
    if (pp + 3 > payload.size()) return false;
    payload[pp++] = static_cast<std::byte>(128u + (seqs.size() >> 8));
    payload[pp++] = static_cast<std::byte>(seqs.size() & 0xFFu);
  }

  payload[pp++] = std::byte{0x00u};  // Predefined LL/OF/ML FSE tables

  ForwardBitWriter bw{payload.subspan(pp)};
  const Seq& last_s = seqs.back();
  std::uint8_t ll_c = ll_to_code(last_s.ll);
  std::uint8_t ml_c = ml_to_code(last_s.ml);
  std::uint8_t of_c = of_to_code(last_s.offset_val);

  std::uint16_t ll_st = PREDEFINED_LL_ENCODE.init_state(ll_c);
  std::uint16_t ml_st = PREDEFINED_ML_ENCODE.init_state(ml_c);
  std::uint16_t of_st = PREDEFINED_OF_ENCODE.init_state(of_c);

  bool ok = bw.write_bits(last_s.ll - LL_BASELINE[ll_c], LL_BITS[ll_c]) &&
            bw.write_bits(last_s.ml - ML_BASELINE[ml_c], ML_BITS[ml_c]) &&
            bw.write_bits(last_s.offset_val - (1u << of_c), of_c);

  for (std::size_t i = seqs.size() - 1; ok && i > 0; --i) {
    const Seq& sq = seqs[i - 1];
    ll_c = ll_to_code(sq.ll);
    ml_c = ml_to_code(sq.ml);
    of_c = of_to_code(sq.offset_val);

    ok = PREDEFINED_OF_ENCODE.encode_symbol(of_st, of_c, bw) &&
         PREDEFINED_ML_ENCODE.encode_symbol(ml_st, ml_c, bw) &&
         PREDEFINED_LL_ENCODE.encode_symbol(ll_st, ll_c, bw) &&
         bw.write_bits(sq.ll - LL_BASELINE[ll_c], LL_BITS[ll_c]) &&
         bw.write_bits(sq.ml - ML_BASELINE[ml_c], ML_BITS[ml_c]) &&
         bw.write_bits(sq.offset_val - (1u << of_c), of_c);
  }

  ok = ok && PREDEFINED_ML_ENCODE.flush_state(ml_st, bw) &&
       PREDEFINED_OF_ENCODE.flush_state(of_st, bw) && PREDEFINED_LL_ENCODE.flush_state(ll_st, bw);

  auto seq_bytes = ok ? bw.finish_with_sentinel() : std::nullopt;
  if (!seq_bytes) {
    return false;
  }

  pp += *seq_bytes;
  return true;
}

[[nodiscard]] std::uint32_t encode_offset_code(std::uint32_t best_off, std::size_t ll,
                                               std::array<std::uint32_t, 3>& rep) noexcept {
  if (ll > 0) {
    if (best_off == rep[0]) return 1;
    if (best_off == rep[1]) {
      rep[1] = rep[0];
      rep[0] = best_off;
      return 2;
    }

    if (best_off == rep[2]) {
      rep[2] = rep[1];
      rep[1] = rep[0];
      rep[0] = best_off;
      return 3;
    }
  } else {
    if (best_off == rep[1]) {
      rep[1] = rep[0];
      rep[0] = best_off;
      return 1;
    }

    if (best_off == rep[2]) {
      rep[2] = rep[1];
      rep[1] = rep[0];
      rep[0] = best_off;
      return 2;
    }

    if (best_off == rep[0] - 1 && rep[0] > 1) {
      rep[2] = rep[1];
      rep[1] = rep[0];
      rep[0] = best_off;
      return 3;
    }
  }

  rep[2] = rep[1];
  rep[1] = rep[0];
  rep[0] = best_off;
  return best_off + 3u;
}
}  // namespace

std::optional<std::size_t> compress_block(std::span<const std::byte> src, std::span<std::byte> dst,
                                          bool emit_checksum) noexcept {
  if (src.size() > CHUNK_BYTES) {
    return std::nullopt;
  }

  std::size_t out_pos = 0;
  if (!write_frame_header(src.size(), emit_checksum, dst, out_pos)) {
    return std::nullopt;
  }

  auto finish_frame = [&]() noexcept -> std::optional<std::size_t> {
    if (!emit_checksum) {
      return out_pos;
    }

    if (dst.size() - out_pos < 4) {
      return std::nullopt;
    }

    ulib::endian::store_le32(dst.subspan(out_pos).first<4>(),
                             static_cast<std::uint32_t>(ulib::hash::xxh64(src) & 0xFFFFFFFFULL));
    return out_pos + 4;
  };

  if (src.empty()) {
    if (dst.size() - out_pos < 3) {
      return std::nullopt;
    }

    ulib::endian::store_le24(dst.subspan(out_pos).first<3>(), 1u);  // Last Raw block, size 0
    out_pos += 3;
    return finish_frame();
  }

  if (ent::histogram::is_uniform_bytes(src)) {
    if (dst.size() - out_pos < 4) {
      return std::nullopt;
    }

    ulib::endian::store_le24(dst.subspan(out_pos).first<3>(),
                             1u | (1u << 1) | (static_cast<std::uint32_t>(src.size()) << 3));
    out_pos += 3;
    dst[out_pos++] = src[0];
    return finish_frame();
  }

  constexpr std::size_t HASH_LOG = 12;
  constexpr std::size_t HASH_SIZE = 1u << HASH_LOG;
  constexpr std::size_t MAX_BLK_SEQS = 768;
  constexpr std::size_t MAX_BLK_LITS = 4096;

  auto hash4 = [](const std::byte* p) noexcept -> std::uint32_t {
    return (ulib::endian::load_le32(std::span<const std::byte, 4>{p, 4}) * 2654435761u) >>
           (32u - HASH_LOG);
  };

  std::array<std::uint16_t, HASH_SIZE> hash_table{};
  std::array<Seq, MAX_BLK_SEQS> seqs{};
  std::array<std::byte, MAX_BLK_LITS> lit_buf{};
  std::array<std::uint32_t, 3> rep = {1, 4, 8};
  std::array<std::uint32_t, 3> blk_rep = rep;

  std::size_t ip = 0;
  std::size_t blk_start = 0;
  std::size_t n_seqs = 0;
  std::size_t n_lits = 0;
  std::size_t anchor = 0;

  auto emit_block = [&](std::size_t blk_end, bool is_last) noexcept -> bool {
    std::size_t raw_len = blk_end - blk_start;
    if (dst.size() - out_pos < 3) {
      return false;
    }

    auto emit_raw_fallback = [&]() noexcept -> bool {
      if (dst.size() - out_pos < 3 + raw_len) {
        return false;
      }

      ulib::endian::store_le24(dst.subspan(out_pos).first<3>(),
                               (is_last ? 1u : 0u) | (static_cast<std::uint32_t>(raw_len) << 3));
      out_pos += 3;
      std::memcpy(dst.data() + out_pos, src.data() + blk_start, raw_len);
      out_pos += raw_len;
      // Decoder does not update repeat offsets on Raw blocks.
      rep = blk_rep;
      return true;
    };

    if (n_seqs == 0 && n_lits < 32) {
      return emit_raw_fallback();
    }

    std::size_t payload_start = out_pos + 3;
    std::size_t max_payload = (raw_len > 1 && payload_start < dst.size())
                                  ? std::min(raw_len - 1, dst.size() - payload_start)
                                  : 0;
    if (max_payload == 0) {
      return emit_raw_fallback();
    }

    std::span<std::byte> payload = dst.subspan(payload_start, max_payload);
    std::span<const std::byte> lits{lit_buf.data(), n_lits};
    std::size_t pp = 0;

    bool lits_ok = try_encode_rle_literals(lits, payload, pp) ||
                   try_encode_huff_literals(lits, payload, pp) ||
                   encode_raw_literals(lits, payload, pp);
    if (!lits_ok || !encode_sequences(std::span<const Seq>{seqs.data(), n_seqs}, payload, pp) ||
        pp >= raw_len) {
      return emit_raw_fallback();
    }

    ulib::endian::store_le24(
        dst.subspan(out_pos).first<3>(),
        (is_last ? 1u : 0u) | (2u << 1) | (static_cast<std::uint32_t>(pp) << 3));
    out_pos = payload_start + pp;
    blk_rep = rep;
    return true;
  };

  while (ip < src.size()) {
    std::size_t best_len = 0;
    std::uint32_t best_off = 0;

    if (ip + 4 <= src.size()) {
      std::uint32_t cur4 = ulib::endian::load_le32(src.subspan(ip).first<4>());
      for (std::size_t r = 0; r < 3; ++r) {
        std::uint32_t off = rep[r];
        if (off > 0 && off <= ip &&
            cur4 == ulib::endian::load_le32(src.subspan(ip - off).first<4>())) {
          std::size_t len = match_length_fast(src.data(), ip, ip - off, src.size());
          if (len > best_len) {
            best_len = len;
            best_off = off;
          }
        }
      }

      std::uint32_t h = hash4(src.data() + ip);
      std::size_t ref = hash_table[h];
      if (ref < ip && ip - ref <= CHUNK_BYTES &&
          cur4 == ulib::endian::load_le32(src.subspan(ref).first<4>())) {
        std::size_t len = match_length_fast(src.data(), ip, ref, src.size());
        if (len > best_len + 1) {
          best_len = len;
          best_off = static_cast<std::uint32_t>(ip - ref);
        }
      }

      hash_table[h] = static_cast<std::uint16_t>(ip);
    }

    if (best_len >= 4) {
      std::size_t ll = ip - anchor;
      if (n_lits + ll > MAX_BLK_LITS || n_seqs >= MAX_BLK_SEQS) {
        if (n_lits + ll <= MAX_BLK_LITS) {
          if (ll > 0) {
            std::memcpy(lit_buf.data() + n_lits, src.data() + anchor, ll);
            n_lits += ll;
          }

          if (!emit_block(ip, false)) {
            return std::nullopt;
          }

          blk_start = ip;
          anchor = ip;
          n_seqs = 0;
          n_lits = 0;
          ll = 0;
        } else {
          if (anchor > blk_start) {
            if (!emit_block(anchor, false)) {
              return std::nullopt;
            }

            blk_start = anchor;
            n_seqs = 0;
            n_lits = 0;
          }

          while (ll > MAX_BLK_LITS) {
            std::memcpy(lit_buf.data(), src.data() + anchor, MAX_BLK_LITS);
            n_lits = MAX_BLK_LITS;
            n_seqs = 0;
            if (!emit_block(anchor + MAX_BLK_LITS, false)) {
              return std::nullopt;
            }

            anchor += MAX_BLK_LITS;
            blk_start = anchor;
            ll -= MAX_BLK_LITS;
            n_lits = 0;
          }
        }
      }

      if (ll > 0) {
        std::memcpy(lit_buf.data() + n_lits, src.data() + anchor, ll);
        n_lits += ll;
      }

      std::uint32_t offset_val = encode_offset_code(best_off, ll, rep);
      seqs[n_seqs++] =
          Seq{static_cast<std::uint16_t>(ll), static_cast<std::uint16_t>(best_len), offset_val};

      if (ip + 6 <= src.size()) {
        hash_table[hash4(src.data() + ip + 2)] = static_cast<std::uint16_t>(ip + 2);
      }

      ip += best_len;
      anchor = ip;
      continue;
    }

    // Flush before advancing when pending literals already fill MAX_BLK_LITS to avoid overflowing
    // lit_buf (fixes 1-byte stack buffer overflow after a match landed exactly at MAX_BLK_LITS).
    if (n_lits + (ip - anchor) >= MAX_BLK_LITS) {
      std::size_t rem = ip - anchor;
      if (rem > 0) {
        std::memcpy(lit_buf.data() + n_lits, src.data() + anchor, rem);
        n_lits += rem;
      }

      if (!emit_block(ip, false)) {
        return std::nullopt;
      }

      blk_start = ip;
      anchor = ip;
      n_seqs = 0;
      n_lits = 0;
    }

    ++ip;
    if (n_lits + (ip - anchor) >= MAX_BLK_LITS) {
      std::size_t rem = ip - anchor;
      std::memcpy(lit_buf.data() + n_lits, src.data() + anchor, rem);
      n_lits += rem;
      if (!emit_block(ip, ip == src.size())) {
        return std::nullopt;
      }

      blk_start = ip;
      anchor = ip;
      n_seqs = 0;
      n_lits = 0;
    }
  }

  if (blk_start < src.size()) {
    std::size_t rem = src.size() - anchor;
    if (rem > 0) {
      std::memcpy(lit_buf.data() + n_lits, src.data() + anchor, rem);
      n_lits += rem;
    }

    if (!emit_block(src.size(), true)) {
      return std::nullopt;
    }
  }

  return finish_frame();
}

bool passes_incompressibility_gate(std::span<const std::byte> data) noexcept {
  if (data.size() < BLOCK_SIZE * 2) {
    return false;
  }

  constexpr std::size_t THRESHOLD = SAMPLE_BYTES - (SAMPLE_BYTES / 8);  // 3584 bytes
  std::array<std::byte, THRESHOLD> probe{};
  bool ok = compress_block(data.first(SAMPLE_BYTES), probe, /*emit_checksum=*/false).has_value();
  ulib::crypto::secure_zero(probe);
  return ok;
}
}  // namespace orbis::zstd