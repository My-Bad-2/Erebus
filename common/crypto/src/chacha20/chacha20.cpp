module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_chacha20;

namespace KLIB_NAMESPACE::crypto {
namespace {
constexpr chacha20::Nonce RNG_NONCE{};

template <bool Xor>
void dispatch_stream(chacha20::KeyView key, std::uint32_t counter, chacha20::NonceView nonce,
                     std::span<std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (data.size() >= 8 * chacha20::BLOCK_BYTES &&
      simd::isa::has_runtime(simd::isa::FeatureBit::Avx2)) {
    detail::chacha20::avx2::stream_8blocks<Xor>(key, counter, nonce, data);
  }

  if (data.size() >= 4 * chacha20::BLOCK_BYTES &&
      simd::isa::has_runtime(simd::isa::FeatureBit::Sse2)) {
    detail::chacha20::sse::stream_4blocks<Xor>(key, counter, nonce, data);
  }

  if (data.empty()) {
    return;
  }

  if (simd::isa::has_runtime(simd::isa::FeatureBit::Sse2)) {
    detail::chacha20::sse::stream_1block<Xor>(key, counter, nonce, data);
    return;
  }
#endif
  detail::chacha20::scalar::stream<Xor>(key, counter, nonce, data);
}
}  // namespace

namespace chacha20 {
void block(KeyView key, std::uint32_t counter, NonceView nonce,
           std::span<std::byte, BLOCK_BYTES> out) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime(simd::isa::FeatureBit::Sse2)) {
    detail::chacha20::sse::block(key, counter, nonce, out);
    return;
  }
#endif
  detail::chacha20::scalar::block(key, counter, nonce, out);
}

void keystream(KeyView key, std::uint32_t counter, NonceView nonce,
               std::span<std::byte> out) noexcept {
  dispatch_stream<false>(key, counter, nonce, out);
}

void xor_stream(KeyView key, std::uint32_t counter, NonceView nonce,
                std::span<std::byte> data) noexcept {
  dispatch_stream<true>(key, counter, nonce, data);
}

void hchacha20(KeyView key, HNonceView nonce, std::span<std::byte, KEY_BYTES> out) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime(simd::isa::FeatureBit::Sse2)) {
    detail::chacha20::sse::hchacha20(key, nonce, out);
    return;
  }
#endif
  detail::chacha20::scalar::hchacha20(key, nonce, out);
}
}  // namespace chacha20

ChaChaRng::ChaChaRng(chacha20::KeyView seed) noexcept { reseed(seed); }

ChaChaRng::ChaChaRng(ChaChaRng&& other) noexcept
    : m_key(other.m_key),
      m_buffer(other.m_buffer),
      m_available(other.m_available),
      m_seeded(other.m_seeded) {
  other.wipe();
}

ChaChaRng& ChaChaRng::operator=(ChaChaRng&& other) noexcept {
  if (this != &other) {
    wipe();
    m_key = other.m_key;
    m_buffer = other.m_buffer;
    m_available = other.m_available;
    m_seeded = other.m_seeded;
    other.wipe();
  }

  return *this;
}

void ChaChaRng::take_buffered(std::span<std::byte>& out) noexcept {
  std::size_t n = std::min<std::size_t>(out.size(), m_available);
  if (n == 0) {
    return;
  }

  auto taken = std::span{m_buffer}.subspan(m_buffer.size() - m_available, n);
  std::memcpy(out.data(), taken.data(), n);
  secure_zero(taken);

  m_available -= static_cast<std::uint32_t>(n);
  out = out.subspan(n);
}

void ChaChaRng::reseed(chacha20::KeyView seed) noexcept {
  if (m_seeded) {
    // Mix new entropy into existing key so a low-entropy reseed cannot weaken state.
    for (std::size_t i = 0; i < chacha20::KEY_BYTES; ++i) {
      m_key[i] ^= seed[i];
    }
  } else {
    std::memcpy(m_key.data(), seed.data(), chacha20::KEY_BYTES);
    m_seeded = true;
  }

  secure_zero(m_buffer);
  m_available = 0;
}

void ChaChaRng::fill(std::span<std::byte> out) noexcept {
  if (out.empty()) {
    return;
  }

  take_buffered(out);

  while (!out.empty()) {
    chacha20::Key key = m_key;
    std::array<std::byte, chacha20::BLOCK_BYTES> first{};
    detail::WipeGuard guard{first, key};
    chacha20::block(key, 0, RNG_NONCE, first);
    std::memcpy(m_key.data(), first.data(), chacha20::KEY_BYTES);

    auto output = std::span{first}.subspan<chacha20::KEY_BYTES>();
    if (out.size() <= output.size()) {
      std::memcpy(out.data(), output.data(), out.size());

      m_available = static_cast<std::uint32_t>(output.size() - out.size());
      if (m_available != 0) {
        std::memcpy(m_buffer.data() + (m_buffer.size() - m_available), output.data() + out.size(),
                    m_available);
      }

      out = {};
    } else {
      std::memcpy(out.data(), output.data(), output.size());
      out = out.subspan(output.size());

      std::size_t chunk = std::min(out.size(), MAX_BYTES_PER_KEY - output.size());
      chacha20::keystream(key, 1, RNG_NONCE, out.first(chunk));
      out = out.subspan(chunk);
    }
  }
}

void ChaChaRng::wipe() noexcept {
  secure_zero(m_key);
  secure_zero(m_buffer);
  m_available = 0;
  m_seeded = false;
}
}  // namespace KLIB_NAMESPACE::crypto
