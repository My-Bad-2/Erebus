module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;
import :bytes;
import :internal_poly1305;

namespace KLIB_NAMESPACE::crypto::poly1305 {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
namespace p = detail::poly1305;
}  // namespace

Mac::Mac(KeyView key) noexcept {
  // RFC 8439 §2.5: clear top 4 bits of bytes 3,7,11,15 and bottom 2 bits of bytes 4,8,12.
  std::uint64_t t0 = load_le64(key.subspan(0).first<8>()) & 0x0FFF'FFFC'0FFF'FFFFul;
  std::uint64_t t1 = load_le64(key.subspan(8).first<8>()) & 0x0FFF'FFFC'0FFF'FFFCul;

  m_r0 = t0 & p::MASK44;
  m_r1 = ((t0 >> 44) | (t1 << 20)) & p::MASK44;
  m_r2 = t1 >> 24;

  m_pad0 = load_le64(key.subspan(16).first<8>());
  m_pad1 = load_le64(key.subspan(24).first<8>());
}

void Mac::ensure_rpow() noexcept {
  if (m_rpow_ready) {
    return;
  }

  std::uint64_t p0 = m_r0;
  std::uint64_t p1 = m_r1;
  std::uint64_t p2 = m_r2;
  m_rpow[0] = p::to_limbs26(p0, p1, p2);
  for (std::size_t i = 1; i < 4; ++i) {
    p::mul_donna(p0, p1, p2, m_r0, m_r1, m_r2);
    p::carry_donna(p0, p1, p2);
    m_rpow[i] = p::to_limbs26(p0, p1, p2);
  }

  m_rpow_ready = true;
}

void Mac::process_4blocks_avx2(std::span<const std::byte> data) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  ensure_rpow();
  p::fold_4blocks_avx2(m_rpow, m_h0, m_h1, m_h2, data);
#else
  (void)data;
#endif
}

void Mac::process_block(std::span<const std::byte, 16> block, bool is_final) noexcept {
  std::uint64_t t0 = load_le64(block.subspan(0).first<8>());
  std::uint64_t t1 = load_le64(block.subspan(8).first<8>());
  std::uint64_t hibit = is_final ? 0 : (1ul << 40);

  m_h0 += t0 & p::MASK44;
  m_h1 += ((t0 >> 44) | (t1 << 20)) & p::MASK44;
  m_h2 += (t1 >> 24) | hibit;

  p::mul_donna(m_h0, m_h1, m_h2, m_r0, m_r1, m_r2);
}

void Mac::update(std::span<const std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  if (m_buf_len > 0) {
    std::size_t take = std::min(16 - m_buf_len, data.size());
    std::memcpy(m_buf.data() + m_buf_len, data.data(), take);
    m_buf_len += take;
    data = data.subspan(take);

    if (m_buf_len == 16) {
      process_block(m_buf, false);
      m_buf_len = 0;
    }
  }

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (data.size() >= 64 && simd::isa::has_runtime(simd::isa::FeatureBit::Avx2)) {
    std::size_t run = data.size() & ~std::size_t{63};
    process_4blocks_avx2(data.first(run));
    data = data.subspan(run);
  }
#endif

  while (data.size() >= 16) {
    process_block(data.first<16>(), false);
    data = data.subspan(16);
  }

  if (!data.empty()) {
    std::memcpy(m_buf.data(), data.data(), data.size());
    m_buf_len = data.size();
  }
}

void Mac::update_zero_pad16(std::size_t unpadded_len) noexcept {
  std::size_t rem = unpadded_len & 15;
  if (rem != 0) {
    static constexpr std::array<std::byte, 16> ZEROS{};
    update(std::span<const std::byte>{ZEROS.data(), 16 - rem});
  }
}

void Mac::finalize(std::span<std::byte, TAG_BYTES> out) noexcept {
  if (m_buf_len > 0) {
    m_buf[m_buf_len] = std::byte{1};
    for (std::size_t i = m_buf_len + 1; i < 16; ++i) {
      m_buf[i] = std::byte{0};
    }

    process_block(m_buf, true);
    m_buf_len = 0;
  }

  p::carry_donna(m_h0, m_h1, m_h2);
  p::carry_donna(m_h0, m_h1, m_h2);

  // Branchless conditional subtraction of p = 2^130 - 5.
  std::uint64_t g0 = m_h0 + 5;
  std::uint64_t c = g0 >> 44;
  g0 &= p::MASK44;
  std::uint64_t g1 = m_h1 + c;
  c = g1 >> 44;
  g1 &= p::MASK44;
  std::uint64_t g2 = m_h2 + c - (1ul << 42);

  std::uint64_t use_g = simd::ct_barrier((g2 >> 63) - 1ul);
  m_h0 = simd::ct_select(use_g, g0, m_h0);
  m_h1 = simd::ct_select(use_g, g1, m_h1);
  m_h2 = simd::ct_select(use_g, g2, m_h2);

  std::uint64_t f0 = m_h0 | (m_h1 << 44);
  std::uint64_t f1 = (m_h1 >> 20) | (m_h2 << 24);

  std::uint128_t acc = (static_cast<std::uint128_t>(f1) << 64) | f0;
  acc += (static_cast<std::uint128_t>(m_pad1) << 64) | m_pad0;

  store_le64(out.subspan(0).first<8>(), static_cast<std::uint64_t>(acc));
  store_le64(out.subspan(8).first<8>(), static_cast<std::uint64_t>(acc >> 64));
  wipe();
}

void Mac::wipe() noexcept {
  secure_zero(m_r0);
  secure_zero(m_r1);
  secure_zero(m_r2);
  secure_zero(m_h0);
  secure_zero(m_h1);
  secure_zero(m_h2);
  secure_zero(m_pad0);
  secure_zero(m_pad1);
  secure_zero(m_rpow);
  m_rpow_ready = false;
  secure_zero(m_buf);
  m_buf_len = 0;
}
}  // namespace KLIB_NAMESPACE::crypto::poly1305
