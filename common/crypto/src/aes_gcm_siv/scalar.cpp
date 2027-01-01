module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_aes_gcm_siv;

namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv::scalar {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
using Bitslice = std::array<std::uint64_t, 8>;

[[nodiscard, gnu::always_inline]] inline std::uint8_t xtime_ct(std::uint8_t x) noexcept {
  std::uint8_t msb_mask = simd::ct_barrier(static_cast<std::uint8_t>(0u - (x >> 7)));
  return static_cast<std::uint8_t>((x << 1) ^ (0x1Bu & msb_mask));
}

// Hacker's Delight 3-step 8x8 bit-matrix transpose (involution).
[[nodiscard, gnu::always_inline]] inline std::uint64_t transpose8x8(std::uint64_t x) noexcept {
  std::uint64_t t = (x ^ (x >> 7)) & 0x00AA'00AA'00AA'00AAul;
  x = x ^ t ^ (t << 7);
  t = (x ^ (x >> 14)) & 0x0000'CCCC'0000'CCCCul;
  x = x ^ t ^ (t << 14);
  t = (x ^ (x >> 28)) & 0x0000'0000'F0F0'F0F0ul;
  x = x ^ t ^ (t << 28);
  return x;
}

// Boyar-Peralta (2010) minimal-gate AES S-box over 8 bitplanes (q[0]=LSB .. q[7]=MSB).
inline void sbox_bitslice(Bitslice& q) noexcept {
  constexpr std::uint64_t kAllOnes = ~std::uint64_t{0};
  std::uint64_t x0 = q[7];
  std::uint64_t x1 = q[6];
  std::uint64_t x2 = q[5];
  std::uint64_t x3 = q[4];
  std::uint64_t x4 = q[3];
  std::uint64_t x5 = q[2];
  std::uint64_t x6 = q[1];
  std::uint64_t x7 = q[0];

  std::uint64_t y14 = x3 ^ x5;
  std::uint64_t y13 = x0 ^ x6;
  std::uint64_t y9 = x0 ^ x3;
  std::uint64_t y8 = x0 ^ x5;
  std::uint64_t t0 = x1 ^ x2;
  std::uint64_t y1 = t0 ^ x7;
  std::uint64_t y4 = y1 ^ x3;
  std::uint64_t y12 = y13 ^ y14;
  std::uint64_t y2 = y1 ^ x0;
  std::uint64_t y5 = y1 ^ x6;
  std::uint64_t y3 = y5 ^ y8;
  std::uint64_t t1 = x4 ^ y12;
  std::uint64_t y15 = t1 ^ x5;
  std::uint64_t y20 = t1 ^ x1;
  std::uint64_t y6 = y15 ^ x7;
  std::uint64_t y10 = y15 ^ t0;
  std::uint64_t y11 = y20 ^ y9;
  std::uint64_t y7 = x7 ^ y11;
  std::uint64_t y17 = y10 ^ y11;
  std::uint64_t y19 = y10 ^ y8;
  std::uint64_t y16 = t0 ^ y11;
  std::uint64_t y21 = y13 ^ y16;
  std::uint64_t y18 = x0 ^ y16;

  std::uint64_t t2 = y12 & y15;
  std::uint64_t t3 = y3 & y6;
  std::uint64_t t4 = t3 ^ t2;
  std::uint64_t t5 = y4 & x7;
  std::uint64_t t6 = t5 ^ t2;
  std::uint64_t t7 = y13 & y16;
  std::uint64_t t8 = y5 & y1;
  std::uint64_t t9 = t8 ^ t7;
  std::uint64_t t10 = y2 & y7;
  std::uint64_t t11 = t10 ^ t7;
  std::uint64_t t12 = y9 & y11;
  std::uint64_t t13 = y14 & y17;
  std::uint64_t t14 = t13 ^ t12;
  std::uint64_t t15 = y8 & y10;
  std::uint64_t t16 = t15 ^ t12;
  std::uint64_t t17 = t4 ^ t14;
  std::uint64_t t18 = t6 ^ t16;
  std::uint64_t t19 = t9 ^ t14;
  std::uint64_t t20 = t11 ^ t16;
  std::uint64_t t21 = t17 ^ y20;
  std::uint64_t t22 = t18 ^ y19;
  std::uint64_t t23 = t19 ^ y21;
  std::uint64_t t24 = t20 ^ y18;
  std::uint64_t t25 = t21 ^ t22;
  std::uint64_t t26 = t21 & t23;
  std::uint64_t t27 = t24 ^ t26;
  std::uint64_t t28 = t25 & t27;
  std::uint64_t t29 = t28 ^ t22;
  std::uint64_t t30 = t23 ^ t24;
  std::uint64_t t31 = t22 ^ t26;
  std::uint64_t t32 = t31 & t30;
  std::uint64_t t33 = t32 ^ t24;
  std::uint64_t t34 = t23 ^ t33;
  std::uint64_t t35 = t27 ^ t33;
  std::uint64_t t36 = t24 & t35;
  std::uint64_t t37 = t36 ^ t34;
  std::uint64_t t38 = t27 ^ t36;
  std::uint64_t t39 = t29 & t38;
  std::uint64_t t40 = t25 ^ t39;
  std::uint64_t t41 = t40 ^ t37;
  std::uint64_t t42 = t29 ^ t33;
  std::uint64_t t43 = t29 ^ t40;
  std::uint64_t t44 = t33 ^ t37;
  std::uint64_t t45 = t42 ^ t41;

  std::uint64_t z0 = t44 & y15;
  std::uint64_t z1 = t37 & y6;
  std::uint64_t z2 = t33 & x7;
  std::uint64_t z3 = t43 & y16;
  std::uint64_t z4 = t40 & y1;
  std::uint64_t z5 = t29 & y7;
  std::uint64_t z6 = t42 & y11;
  std::uint64_t z7 = t45 & y17;
  std::uint64_t z8 = t41 & y10;
  std::uint64_t z9 = t44 & y12;
  std::uint64_t z10 = t37 & y3;
  std::uint64_t z11 = t33 & y4;
  std::uint64_t z12 = t43 & y13;
  std::uint64_t z13 = t40 & y5;
  std::uint64_t z14 = t29 & y2;
  std::uint64_t z15 = t42 & y9;
  std::uint64_t z16 = t45 & y14;
  std::uint64_t z17 = t41 & y8;

  std::uint64_t t46 = z15 ^ z16;
  std::uint64_t t47 = z10 ^ z11;
  std::uint64_t t48 = z5 ^ z13;
  std::uint64_t t49 = z9 ^ z10;
  std::uint64_t t50 = z2 ^ z12;
  std::uint64_t t51 = z2 ^ z5;
  std::uint64_t t52 = z7 ^ z8;
  std::uint64_t t53 = z0 ^ z3;
  std::uint64_t t54 = z6 ^ z7;
  std::uint64_t t55 = z16 ^ z17;
  std::uint64_t t56 = z12 ^ t48;
  std::uint64_t t57 = t50 ^ t53;
  std::uint64_t t58 = z4 ^ t46;
  std::uint64_t t59 = z3 ^ t54;
  std::uint64_t t60 = t46 ^ t57;
  std::uint64_t t61 = z14 ^ t57;
  std::uint64_t t62 = t52 ^ t58;
  std::uint64_t t63 = t49 ^ t58;
  std::uint64_t t64 = z4 ^ t59;
  std::uint64_t t65 = t61 ^ t62;
  std::uint64_t t66 = z1 ^ t63;
  std::uint64_t t67 = t64 ^ t65;

  q[0] = t48 ^ (t60 ^ kAllOnes);
  q[1] = t56 ^ (t62 ^ kAllOnes);
  q[2] = t47 ^ t65;
  q[3] = t51 ^ t66;
  q[4] = t53 ^ t66;
  q[5] = t55 ^ (t67 ^ kAllOnes);
  q[6] = t64 ^ ((t53 ^ t66) ^ kAllOnes);
  q[7] = t59 ^ t63;
}

inline void sub_word_ct(std::array<std::uint8_t, 4>& w) noexcept {
  Bitslice q{};
  WipeGuard guard{q};
  for (std::size_t b = 0; b < 4; ++b) {
    for (std::size_t j = 0; j < 8; ++j) {
      q[j] |= (static_cast<std::uint64_t>((w[b] >> j) & 1u) << b);
    }
  }

  sbox_bitslice(q);
  for (std::size_t b = 0; b < 4; ++b) {
    std::uint8_t out = 0;
    for (std::size_t j = 0; j < 8; ++j) {
      out |= static_cast<std::uint8_t>(((q[j] >> b) & 1ul) << j);
    }

    w[b] = out;
  }
}

// Bit layout for 4 parallel blocks: bit = 16 * row + 4 * col + block_idx (8 * g + 4 * (col&1) + k).
inline void pack_4_blocks(const std::array<std::array<std::byte, 16>, 4>& blocks,
                          Bitslice& q) noexcept {
  q.fill(0);
  for (std::size_t g = 0; g < 8; ++g) {
    std::size_t row = g >> 1;
    std::size_t col_base = (g & 1) << 1;
    std::size_t i0 = 4 * col_base + row;
    std::size_t i1 = 4 * (col_base + 1) + row;
    std::uint64_t w = static_cast<std::uint64_t>(blocks[0][i0]) |
                      (static_cast<std::uint64_t>(blocks[1][i0]) << 8) |
                      (static_cast<std::uint64_t>(blocks[2][i0]) << 16) |
                      (static_cast<std::uint64_t>(blocks[3][i0]) << 24) |
                      (static_cast<std::uint64_t>(blocks[0][i1]) << 32) |
                      (static_cast<std::uint64_t>(blocks[1][i1]) << 40) |
                      (static_cast<std::uint64_t>(blocks[2][i1]) << 48) |
                      (static_cast<std::uint64_t>(blocks[3][i1]) << 56);
    w = transpose8x8(w);
    std::size_t shift = g * 8;
    for (std::size_t j = 0; j < 8; ++j) {
      q[j] |= ((w >> (j * 8)) & 0xFFul) << shift;
    }
  }
}

inline void unpack_4_blocks(const Bitslice& q,
                            std::array<std::array<std::byte, 16>, 4>& blocks) noexcept {
  for (std::size_t g = 0; g < 8; ++g) {
    std::size_t shift = g * 8;
    std::uint64_t w = 0;
    for (std::size_t j = 0; j < 8; ++j) {
      w |= ((q[j] >> shift) & 0xFFul) << (j * 8);
    }

    w = transpose8x8(w);
    std::size_t row = g >> 1;
    std::size_t col_base = (g & 1) << 1;
    std::size_t i0 = 4 * col_base + row;
    std::size_t i1 = 4 * (col_base + 1) + row;
    blocks[0][i0] = static_cast<std::byte>(w);
    blocks[1][i0] = static_cast<std::byte>(w >> 8);
    blocks[2][i0] = static_cast<std::byte>(w >> 16);
    blocks[3][i0] = static_cast<std::byte>(w >> 24);
    blocks[0][i1] = static_cast<std::byte>(w >> 32);
    blocks[1][i1] = static_cast<std::byte>(w >> 40);
    blocks[2][i1] = static_cast<std::byte>(w >> 48);
    blocks[3][i1] = static_cast<std::byte>(w >> 56);
  }
}

inline void pack_round_key(const std::uint8_t* rk_bytes, Bitslice& q) noexcept {
  q.fill(0);
  for (std::size_t col = 0; col < 4; ++col) {
    for (std::size_t row = 0; row < 4; ++row) {
      std::uint8_t byte = rk_bytes[4 * col + row];
      unsigned base = static_cast<unsigned>(16 * row + 4 * col);
      for (std::size_t j = 0; j < 8; ++j) {
        std::uint64_t bit_replicated = ((byte >> j) & 1u) ? 0xFul : 0ul;
        q[j] |= (bit_replicated << base);
      }
    }
  }
}

inline void add_round_key(Bitslice& q, const Bitslice& rk) noexcept {
  for (std::size_t j = 0; j < 8; ++j) {
    q[j] ^= rk[j];
  }
}

inline void shift_rows(Bitslice& q) noexcept {
  for (std::size_t j = 0; j < 8; ++j) {
    std::uint64_t v = q[j];
    std::uint64_t r0 = v & 0x0000'0000'0000'FFFFul;
    std::uint64_t r1 = (v >> 16) & 0xFFFFul;
    std::uint64_t r2 = (v >> 32) & 0xFFFFul;
    std::uint64_t r3 = (v >> 48) & 0xFFFFul;

    std::uint64_t s1 = ((r1 >> 4) | (r1 << 12)) & 0xFFFFul;
    std::uint64_t s2 = ((r2 >> 8) | (r2 << 8)) & 0xFFFFul;
    std::uint64_t s3 = ((r3 >> 12) | (r3 << 4)) & 0xFFFFul;

    q[j] = r0 | (s1 << 16) | (s2 << 32) | (s3 << 48);
  }
}

inline void mix_columns(Bitslice& q) noexcept {
  std::array<std::uint64_t, 8> t{};
  std::array<std::uint64_t, 8> s{};
  for (std::size_t j = 0; j < 8; ++j) {
    t[j] = q[j] ^ std::rotr(q[j], 16);
    s[j] = t[j] ^ std::rotr(t[j], 32);
  }

  // out[r] = q[r] ^ (a0^a1^a2^a3) ^ xtime(q[r] ^ q[(r+1)%4]).
  q[0] ^= s[0] ^ t[7];
  q[1] ^= s[1] ^ t[0] ^ t[7];
  q[2] ^= s[2] ^ t[1];
  q[3] ^= s[3] ^ t[2] ^ t[7];
  q[4] ^= s[4] ^ t[3] ^ t[7];
  q[5] ^= s[5] ^ t[4];
  q[6] ^= s[6] ^ t[5];
  q[7] ^= s[7] ^ t[6];
}

template <std::size_t KeyBytes>
struct AesKeySchedule {
  static constexpr std::size_t kRounds = kAesRounds<KeyBytes>;
  static constexpr std::size_t kNumKeys = kAesRoundKeys<KeyBytes>;
  std::array<Bitslice, kNumKeys> rk{};

  explicit AesKeySchedule(std::span<const std::byte, KeyBytes> key) noexcept {
    std::array<std::uint8_t, kNumKeys * 16> raw{};
    WipeGuard guard{raw};
    for (std::size_t i = 0; i < KeyBytes; ++i) {
      raw[i] = static_cast<std::uint8_t>(key[i]);
    }

    std::uint8_t rcon = 0x01u;
    std::size_t bytes = KeyBytes;
    while (bytes < raw.size()) {
      std::array<std::uint8_t, 4> t{raw[bytes - 4], raw[bytes - 3], raw[bytes - 2], raw[bytes - 1]};
      if ((bytes % KeyBytes) == 0) {
        std::uint8_t tmp = t[0];
        t[0] = t[1];
        t[1] = t[2];
        t[2] = t[3];
        t[3] = tmp;
        sub_word_ct(t);
        t[0] ^= rcon;
        rcon = xtime_ct(rcon);
      } else if constexpr (KeyBytes == 32) {
        if ((bytes % 32) == 16) {
          sub_word_ct(t);
        }
      }

      for (std::size_t i = 0; i < 4; ++i) {
        raw[bytes + i] = static_cast<std::uint8_t>(raw[bytes - KeyBytes + i] ^ t[i]);
      }

      bytes += 4;
    }

    for (std::size_t r = 0; r < kNumKeys; ++r) {
      pack_round_key(raw.data() + r * 16, rk[r]);
    }
  }

  ~AesKeySchedule() noexcept { secure_zero(rk); }

  AesKeySchedule(const AesKeySchedule&) = delete;
  AesKeySchedule& operator=(const AesKeySchedule&) = delete;

  void encrypt_4_blocks(std::array<std::array<std::byte, 16>, 4>& blocks) const noexcept {
    Bitslice q{};
    WipeGuard guard{q};
    pack_4_blocks(blocks, q);
    add_round_key(q, rk[0]);
    for (std::size_t r = 1; r < kRounds; ++r) {
      sbox_bitslice(q);
      shift_rows(q);
      mix_columns(q);
      add_round_key(q, rk[r]);
    }

    sbox_bitslice(q);
    shift_rows(q);
    add_round_key(q, rk[kRounds]);
    unpack_4_blocks(q, blocks);
  }

  void encrypt_block(std::span<const std::byte, 16> in,
                     std::span<std::byte, 16> out) const noexcept {
    std::array<std::array<std::byte, 16>, 4> blocks{};
    WipeGuard guard{blocks};
    std::memcpy(blocks[0].data(), in.data(), 16);
    encrypt_4_blocks(blocks);
    std::memcpy(out.data(), blocks[0].data(), 16);
  }
};

// BearSSL constant-time carryless 32x32->64 multiply: 4-bit holes keep XOR carries isolated.
[[nodiscard, gnu::always_inline]] inline std::uint64_t bmul32(std::uint32_t x,
                                                              std::uint32_t y) noexcept {
  std::uint64_t x0 = x & 0x1111'1111u;
  std::uint64_t x1 = x & 0x2222'2222u;
  std::uint64_t x2 = x & 0x4444'4444u;
  std::uint64_t x3 = x & 0x8888'8888u;
  std::uint64_t y0 = y & 0x1111'1111u;
  std::uint64_t y1 = y & 0x2222'2222u;
  std::uint64_t y2 = y & 0x4444'4444u;
  std::uint64_t y3 = y & 0x8888'8888u;

  std::uint64_t z0 = (x0 * y0) ^ (x1 * y3) ^ (x2 * y2) ^ (x3 * y1);
  std::uint64_t z1 = (x0 * y1) ^ (x1 * y0) ^ (x2 * y3) ^ (x3 * y2);
  std::uint64_t z2 = (x0 * y2) ^ (x1 * y1) ^ (x2 * y0) ^ (x3 * y3);
  std::uint64_t z3 = (x0 * y3) ^ (x1 * y2) ^ (x2 * y1) ^ (x3 * y0);

  return (z0 & 0x1111'1111'1111'1111ul) | (z1 & 0x2222'2222'2222'2222ul) |
         (z2 & 0x4444'4444'4444'4444ul) | (z3 & 0x8888'8888'8888'8888ul);
}

[[gnu::always_inline]] inline void bmul64(std::uint64_t a, std::uint64_t b, std::uint64_t& lo,
                                          std::uint64_t& hi) noexcept {
  std::uint32_t a0 = static_cast<std::uint32_t>(a);
  std::uint32_t a1 = static_cast<std::uint32_t>(a >> 32);
  std::uint32_t b0 = static_cast<std::uint32_t>(b);
  std::uint32_t b1 = static_cast<std::uint32_t>(b >> 32);

  std::uint64_t c0 = bmul32(a0, b0);
  std::uint64_t c2 = bmul32(a1, b1);
  std::uint64_t c1 = bmul32(a0 ^ a1, b0 ^ b1) ^ c0 ^ c2;
  lo = c0 ^ (c1 << 32);
  hi = c2 ^ (c1 >> 32);
}

// Constant-time GF(2^128) Karatsuba multiply + 2-step Montgomery reduction (a * b * x^-128).
inline void polyval_mul_ct(std::array<std::uint64_t, 2>& acc,
                           const std::array<std::uint64_t, 2>& h) noexcept {
  constexpr std::uint64_t kQ = 0xC200'0000'0000'0000ul;
  std::uint64_t a0 = acc[0];
  std::uint64_t a1 = acc[1];

  std::uint64_t c0_lo = 0;
  std::uint64_t c0_hi = 0;
  std::uint64_t c2_lo = 0;
  std::uint64_t c2_hi = 0;
  std::uint64_t cm_lo = 0;
  std::uint64_t cm_hi = 0;
  bmul64(a0, h[0], c0_lo, c0_hi);
  bmul64(a1, h[1], c2_lo, c2_hi);
  bmul64(a0 ^ a1, h[0] ^ h[1], cm_lo, cm_hi);

  std::uint64_t mid_lo = cm_lo ^ c0_lo ^ c2_lo;
  std::uint64_t mid_hi = cm_hi ^ c0_hi ^ c2_hi;
  std::uint64_t lo0 = c0_lo;
  std::uint64_t lo1 = c0_hi ^ mid_lo;
  std::uint64_t hi0 = c2_lo ^ mid_hi;
  std::uint64_t hi1 = c2_hi;

  std::uint64_t t1_lo = 0;
  std::uint64_t t1_hi = 0;
  bmul64(lo0, kQ, t1_lo, t1_hi);
  std::uint64_t d1 = lo1 ^ t1_lo;
  std::uint64_t d2 = hi0 ^ lo0 ^ t1_hi;

  std::uint64_t t2_lo = 0;
  std::uint64_t t2_hi = 0;
  bmul64(d1, kQ, t2_lo, t2_hi);
  acc[0] = d2 ^ t2_lo;
  acc[1] = hi1 ^ d1 ^ t2_hi;
}

class Polyval {
  std::array<std::uint64_t, 2> m_h{};
  std::array<std::uint64_t, 2> m_s{};

 public:
  explicit Polyval(std::span<const std::byte, 16> h) noexcept {
    m_h[0] = load_le64(h.first<8>());
    m_h[1] = load_le64(h.last<8>());
  }

  ~Polyval() noexcept {
    secure_zero(m_h);
    secure_zero(m_s);
  }

  void update_block(std::span<const std::byte, 16> blk) noexcept {
    m_s[0] ^= load_le64(blk.first<8>());
    m_s[1] ^= load_le64(blk.last<8>());
    polyval_mul_ct(m_s, m_h);
  }

  void update_padded(std::span<const std::byte> data) noexcept {
    std::size_t off = 0;
    while (off + 16 <= data.size()) {
      update_block(data.subspan(off, 16).first<16>());
      off += 16;
    }

    if (off < data.size()) {
      std::array<std::byte, 16> tail{};
      WipeGuard guard{tail};
      std::memcpy(tail.data(), data.data() + off, data.size() - off);
      update_block(tail);
    }
  }

  void finish_lengths(std::size_t aad_len, std::size_t pt_len,
                      std::span<std::byte, 16> out) noexcept {
    std::array<std::byte, 16> len_blk{};
    store_le64(std::span{len_blk}.first<8>(), static_cast<std::uint64_t>(aad_len) * 8ul);
    store_le64(std::span{len_blk}.last<8>(), static_cast<std::uint64_t>(pt_len) * 8ul);
    update_block(len_blk);
    store_le64(out.first<8>(), m_s[0]);
    store_le64(out.last<8>(), m_s[1]);
  }
};

template <std::size_t KeyBytes>
void derive_keys(const AesKeySchedule<KeyBytes>& kgk, std::span<const std::byte, kNonceBytes> nonce,
                 std::array<std::byte, 16>& auth_key,
                 std::array<std::byte, KeyBytes>& enc_key) noexcept {
  constexpr std::uint32_t kBlocks = (KeyBytes == 16) ? 4u : 6u;
  std::array<std::array<std::byte, 16>, 4> batch{};
  WipeGuard guard{batch};
  for (std::uint32_t i = 0; i < 4; ++i) {
    store_le32(std::span{batch[i]}.first<4>(), i);
    std::memcpy(batch[i].data() + 4, nonce.data(), kNonceBytes);
  }

  kgk.encrypt_4_blocks(batch);
  std::memcpy(auth_key.data(), batch[0].data(), 8);
  std::memcpy(auth_key.data() + 8, batch[1].data(), 8);
  std::memcpy(enc_key.data(), batch[2].data(), 8);
  std::memcpy(enc_key.data() + 8, batch[3].data(), 8);

  if constexpr (KeyBytes == 32) {
    batch = {};
    for (std::uint32_t i = 4; i < kBlocks; ++i) {
      store_le32(std::span{batch[i - 4]}.first<4>(), i);
      std::memcpy(batch[i - 4].data() + 4, nonce.data(), kNonceBytes);
    }

    kgk.encrypt_4_blocks(batch);
    std::memcpy(enc_key.data() + 16, batch[0].data(), 8);
    std::memcpy(enc_key.data() + 24, batch[1].data(), 8);
  }
}

template <std::size_t KeyBytes>
void finish_tag(const AesKeySchedule<KeyBytes>& enc_ks, Polyval& pv,
                std::span<const std::byte, kNonceBytes> nonce, std::size_t aad_len,
                std::size_t pt_len, std::span<std::byte, kTagBytes> tag_out) noexcept {
  std::array<std::byte, 16> s{};
  WipeGuard guard{s};
  pv.finish_lengths(aad_len, pt_len, s);
  for (std::size_t i = 0; i < kNonceBytes; ++i) {
    s[i] ^= nonce[i];
  }

  s[15] &= std::byte{0x7F};
  enc_ks.encrypt_block(s, tag_out);
}

template <std::size_t KeyBytes>
void aes_ctr_xor(const AesKeySchedule<KeyBytes>& enc_ks, std::span<const std::byte, kTagBytes> tag,
                 std::span<std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  std::array<std::byte, 16> ctr{};
  std::array<std::array<std::byte, 16>, 4> ks{};
  WipeGuard guard{ctr, ks};
  std::memcpy(ctr.data(), tag.data(), kTagBytes);
  ctr[15] |= std::byte{0x80};
  std::uint32_t c = load_le32(std::span{ctr}.first<4>());

  std::size_t off = 0;
  while (off < data.size()) {
    for (std::size_t b = 0; b < 4; ++b) {
      std::memcpy(ks[b].data(), ctr.data(), 16);
      store_le32(std::span{ks[b]}.first<4>(), c + static_cast<std::uint32_t>(b));
    }

    enc_ks.encrypt_4_blocks(ks);
    for (std::size_t b = 0; b < 4 && off < data.size(); ++b) {
      std::size_t chunk = std::min<std::size_t>(16, data.size() - off);
      for (std::size_t i = 0; i < chunk; ++i) {
        data[off + i] ^= ks[b][i];
      }

      off += chunk;
    }

    c += 4u;
  }
}

template <std::size_t KeyBytes, bool InPlace>
bool decrypt_and_verify(
    std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
    std::span<const std::byte> aad,
    std::conditional_t<InPlace, std::span<std::byte>, std::span<const std::byte>> data,
    std::span<const std::byte, kTagBytes> tag) noexcept {
  AesKeySchedule<KeyBytes> kgk{key};
  std::array<std::byte, 16> auth_key{};
  std::array<std::byte, KeyBytes> enc_key{};
  std::array<std::byte, 16> ctr{};
  std::array<std::array<std::byte, 16>, 4> ks{};
  std::array<std::byte, 16> pt{};
  std::array<std::byte, kTagBytes> expected{};
  WipeGuard guard{auth_key, enc_key, ctr, ks, pt, expected};

  derive_keys(kgk, nonce, auth_key, enc_key);
  AesKeySchedule<KeyBytes> enc_ks{enc_key};

  Polyval pv{auth_key};
  pv.update_padded(aad);

  std::memcpy(ctr.data(), tag.data(), kTagBytes);
  ctr[15] |= std::byte{0x80};
  std::uint32_t c = load_le32(std::span{ctr}.first<4>());

  std::size_t off = 0;
  while (off < data.size()) {
    for (std::size_t b = 0; b < 4; ++b) {
      std::memcpy(ks[b].data(), ctr.data(), 16);
      store_le32(std::span{ks[b]}.first<4>(), c + static_cast<std::uint32_t>(b));
    }

    enc_ks.encrypt_4_blocks(ks);
    for (std::size_t b = 0; b < 4 && off < data.size(); ++b) {
      pt.fill(std::byte{0});
      std::size_t chunk = std::min<std::size_t>(16, data.size() - off);
      for (std::size_t i = 0; i < chunk; ++i) {
        pt[i] = data[off + i] ^ ks[b][i];
        if constexpr (InPlace) {
          data[off + i] = pt[i];
        }
      }

      pv.update_block(pt);
      off += chunk;
    }

    c += 4u;
  }

  finish_tag(enc_ks, pv, nonce, aad.size(), data.size(), expected);
  bool ok = equal_constant_time(expected, tag);
  if constexpr (InPlace) {
    if (!ok) {
      // Wipe unauthenticated output rather than re-running CTR (RFC 8452 §5).
      secure_zero(data);
    }
  }

  return ok;
}
}  // namespace

template <std::size_t KeyBytes>
void seal(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
          std::span<const std::byte> aad, std::span<std::byte> data,
          std::span<std::byte, kTagBytes> tag_out) noexcept {
  AesKeySchedule<KeyBytes> kgk{key};
  std::array<std::byte, 16> auth_key{};
  std::array<std::byte, KeyBytes> enc_key{};
  WipeGuard guard{auth_key, enc_key};
  derive_keys(kgk, nonce, auth_key, enc_key);
  AesKeySchedule<KeyBytes> enc_ks{enc_key};

  Polyval pv{auth_key};
  pv.update_padded(aad);
  pv.update_padded(data);
  finish_tag(enc_ks, pv, nonce, aad.size(), data.size(), tag_out);
  aes_ctr_xor(enc_ks, tag_out, data);
}

template <std::size_t KeyBytes>
bool verify_tag(std::span<const std::byte, KeyBytes> key,
                std::span<const std::byte, kNonceBytes> nonce, std::span<const std::byte> aad,
                std::span<const std::byte> ciphertext,
                std::span<const std::byte, kTagBytes> tag) noexcept {
  return decrypt_and_verify<KeyBytes, false>(key, nonce, aad, ciphertext, tag);
}

template <std::size_t KeyBytes>
bool open(std::span<const std::byte, KeyBytes> key, std::span<const std::byte, kNonceBytes> nonce,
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
}  // namespace KLIB_NAMESPACE::crypto::detail::aes_gcm_siv::scalar
