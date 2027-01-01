module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import :bytes;
import :internal_wipe;
import :internal_chacha20;

namespace KLIB_NAMESPACE::crypto::detail::chacha20::scalar {
namespace {
using State = std::array<std::uint32_t, 16>;

[[gnu::always_inline]] void quarter_round(std::uint32_t& a, std::uint32_t& b, std::uint32_t& c,
                                          std::uint32_t& d) noexcept {
  a += b;
  d = std::rotl(d ^ a, 16);
  c += d;
  b = std::rotl(b ^ c, 12);
  a += b;
  d = std::rotl(d ^ a, 8);
  c += d;
  b = std::rotl(b ^ c, 7);
}

[[gnu::always_inline]] void double_rounds(State& x) noexcept {
  for (int round = 0; round < 10; ++round) {
    quarter_round(x[0], x[4], x[8], x[12]);
    quarter_round(x[1], x[5], x[9], x[13]);
    quarter_round(x[2], x[6], x[10], x[14]);
    quarter_round(x[3], x[7], x[11], x[15]);

    quarter_round(x[0], x[5], x[10], x[15]);
    quarter_round(x[1], x[6], x[11], x[12]);
    quarter_round(x[2], x[7], x[8], x[13]);
    quarter_round(x[3], x[4], x[9], x[14]);
  }
}

[[nodiscard]] State initial_state(crypto::chacha20::KeyView key, std::uint32_t counter,
                                  crypto::chacha20::NonceView nonce) noexcept {
  State s{};
  s[0] = SIGMA[0];
  s[1] = SIGMA[1];
  s[2] = SIGMA[2];
  s[3] = SIGMA[3];

  for (std::size_t i = 0; i < 8; ++i) {
    s[4 + i] = load_le32(key.subspan(4 * i).template first<4>());
  }

  s[12] = counter;
  for (std::size_t i = 0; i < 3; ++i) {
    s[13 + i] = load_le32(nonce.subspan(4 * i).template first<4>());
  }

  return s;
}

template <bool Xor>
void next_block(State& input, std::span<std::byte, crypto::chacha20::BLOCK_BYTES> out) noexcept {
  State x = input;
  WipeGuard guard{x};
  double_rounds(x);

  for (std::size_t i = 0; i < 16; ++i) {
    auto word_out = out.subspan(4 * i).template first<4>();
    std::uint32_t val = x[i] + input[i];
    if constexpr (Xor) {
      val ^= load_le32(word_out);
    }

    store_le32(word_out, val);
  }

  ++input[12];
}
}  // namespace

void block(crypto::chacha20::KeyView key, std::uint32_t counter, crypto::chacha20::NonceView nonce,
           std::span<std::byte, crypto::chacha20::BLOCK_BYTES> out) noexcept {
  State state = initial_state(key, counter, nonce);
  WipeGuard guard{state};
  next_block<false>(state, out);
}

template <bool Xor>
void stream(crypto::chacha20::KeyView key, std::uint32_t counter, crypto::chacha20::NonceView nonce,
            std::span<std::byte> data) noexcept {
  State state = initial_state(key, counter, nonce);
  WipeGuard guard{state};

  while (data.size() >= crypto::chacha20::BLOCK_BYTES) {
    next_block<Xor>(state, data.first<crypto::chacha20::BLOCK_BYTES>());
    data = data.subspan(crypto::chacha20::BLOCK_BYTES);
  }

  if (!data.empty()) {
    std::array<std::byte, crypto::chacha20::BLOCK_BYTES> block_bytes{};
    WipeGuard guard_tail{block_bytes};
    next_block<false>(state, block_bytes);
    if constexpr (!Xor) {
      std::memcpy(data.data(), block_bytes.data(), data.size());
    } else {
      for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] ^= block_bytes[i];
      }
    }
  }
}

void hchacha20(crypto::chacha20::KeyView key, crypto::chacha20::HNonceView nonce,
               std::span<std::byte, crypto::chacha20::KEY_BYTES> out) noexcept {
  State x{};
  WipeGuard guard{x};
  x[0] = SIGMA[0];
  x[1] = SIGMA[1];
  x[2] = SIGMA[2];
  x[3] = SIGMA[3];

  for (std::size_t i = 0; i < 8; ++i) {
    x[4 + i] = load_le32(key.subspan(4 * i).template first<4>());
  }

  for (std::size_t i = 0; i < 4; ++i) {
    x[12 + i] = load_le32(nonce.subspan(4 * i).template first<4>());
  }

  double_rounds(x);

  for (std::size_t i = 0; i < 4; ++i) {
    store_le32(out.subspan(4 * i).template first<4>(), x[i]);
    store_le32(out.subspan(16 + (4 * i)).template first<4>(), x[12 + i]);
  }
}

template void stream<false>(crypto::chacha20::KeyView, std::uint32_t, crypto::chacha20::NonceView,
                            std::span<std::byte>) noexcept;
template void stream<true>(crypto::chacha20::KeyView, std::uint32_t, crypto::chacha20::NonceView,
                           std::span<std::byte>) noexcept;
}  // namespace KLIB_NAMESPACE::crypto::detail::chacha20::scalar
