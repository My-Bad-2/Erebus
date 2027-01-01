module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_chacha20;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace KLIB_NAMESPACE::crypto::detail::chacha20::sse {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
using S = simd::Simd<16>;
using Vec = S::Vec;

struct State {
  Vec r0;
  Vec r1;
  Vec r2;
  Vec r3;
};

[[gnu::always_inline]] void quarter_round(Vec& a, Vec& b, Vec& c, Vec& d) noexcept {
  a = S::add_u32(a, b);
  d = S::template rotl_u32<16>(S::bit_xor(d, a));
  c = S::add_u32(c, d);
  b = S::template rotl_u32<12>(S::bit_xor(b, c));
  a = S::add_u32(a, b);
  d = S::template rotl_u32<8>(S::bit_xor(d, a));
  c = S::add_u32(c, d);
  b = S::template rotl_u32<7>(S::bit_xor(b, c));
}

[[nodiscard]] State initial_state(crypto::chacha20::KeyView key, std::uint32_t counter,
                                  crypto::chacha20::NonceView nonce) noexcept {
  return State{
      .r0 = S::make_u32(SIGMA[0], SIGMA[1], SIGMA[2], SIGMA[3]),
      .r1 = S::load(key.data()),
      .r2 = S::load(key.data() + 16),
      .r3 = S::make_u32(counter, load_le32(nonce.subspan(0).template first<4>()),
                        load_le32(nonce.subspan(4).template first<4>()),
                        load_le32(nonce.subspan(8).template first<4>())),
  };
}

template <bool Xor>
void next_block(State& input, std::span<std::byte, crypto::chacha20::BLOCK_BYTES> out) noexcept {
  State x = input;
  WipeGuard guard{x};
  for (int round = 0; round < 10; ++round) {
    quarter_round(x.r0, x.r1, x.r2, x.r3);

    x.r1 = S::template rotate_lanes_u32<1>(x.r1);
    x.r2 = S::template rotate_lanes_u32<2>(x.r2);
    x.r3 = S::template rotate_lanes_u32<3>(x.r3);

    quarter_round(x.r0, x.r1, x.r2, x.r3);

    x.r1 = S::template rotate_lanes_u32<-1>(x.r1);
    x.r2 = S::template rotate_lanes_u32<-2>(x.r2);
    x.r3 = S::template rotate_lanes_u32<-3>(x.r3);
  }

  Vec o0 = S::add_u32(x.r0, input.r0);
  Vec o1 = S::add_u32(x.r1, input.r1);
  Vec o2 = S::add_u32(x.r2, input.r2);
  Vec o3 = S::add_u32(x.r3, input.r3);

  std::byte* dst = out.data();
  if constexpr (Xor) {
    S::xor_store(dst + 0, o0);
    S::xor_store(dst + 16, o1);
    S::xor_store(dst + 32, o2);
    S::xor_store(dst + 48, o3);
  } else {
    S::store(dst + 0, o0);
    S::store(dst + 16, o1);
    S::store(dst + 32, o2);
    S::store(dst + 48, o3);
  }

  // Wrap counter lane modulo 2^32 without carrying into nonce words.
  input.r3 = S::add_u32(input.r3, S::make_u32(1, 0, 0, 0));
}
}  // namespace

void block(crypto::chacha20::KeyView key, std::uint32_t counter, crypto::chacha20::NonceView nonce,
           std::span<std::byte, crypto::chacha20::BLOCK_BYTES> out) noexcept {
  State state = initial_state(key, counter, nonce);
  WipeGuard guard{state};
  next_block<false>(state, out);
}

template <bool Xor>
void stream_4blocks(crypto::chacha20::KeyView key, std::uint32_t& counter,
                    crypto::chacha20::NonceView nonce, std::span<std::byte>& data) noexcept {
  constexpr std::size_t kBlk = crypto::chacha20::BLOCK_BYTES;
  std::array<Vec, 16> init{};
  WipeGuard guard{init};
  init[0] = S::broadcast_u32(SIGMA[0]);
  init[1] = S::broadcast_u32(SIGMA[1]);
  init[2] = S::broadcast_u32(SIGMA[2]);
  init[3] = S::broadcast_u32(SIGMA[3]);
  for (std::size_t i = 0; i < 8; ++i) {
    init[4 + i] = S::broadcast_u32(load_le32(key.subspan(4 * i).template first<4>()));
  }

  init[13] = S::broadcast_u32(load_le32(nonce.subspan(0).template first<4>()));
  init[14] = S::broadcast_u32(load_le32(nonce.subspan(4).template first<4>()));
  init[15] = S::broadcast_u32(load_le32(nonce.subspan(8).template first<4>()));

  while (data.size() >= 4 * kBlk) {
    init[12] = S::make_u32(counter + 0u, counter + 1u, counter + 2u, counter + 3u);
    std::array<Vec, 16> x = init;
    WipeGuard guard_x{x};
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

    for (std::size_t i = 0; i < 16; ++i) {
      x[i] = S::add_u32(x[i], init[i]);
    }

    std::byte* dst = data.data();
    for (std::size_t q = 0; q < 4; ++q) {
      Vec r0 = x[q * 4 + 0];
      Vec r1 = x[q * 4 + 1];
      Vec r2 = x[q * 4 + 2];
      Vec r3 = x[q * 4 + 3];
      S::transpose4x4_u32(r0, r1, r2, r3);
      if constexpr (Xor) {
        S::xor_store(dst + 0 * kBlk + q * 16, r0);
        S::xor_store(dst + 1 * kBlk + q * 16, r1);
        S::xor_store(dst + 2 * kBlk + q * 16, r2);
        S::xor_store(dst + 3 * kBlk + q * 16, r3);
      } else {
        S::store(dst + 0 * kBlk + q * 16, r0);
        S::store(dst + 1 * kBlk + q * 16, r1);
        S::store(dst + 2 * kBlk + q * 16, r2);
        S::store(dst + 3 * kBlk + q * 16, r3);
      }
    }

    counter += 4u;
    data = data.subspan(4 * kBlk);
  }
}

template <bool Xor>
void stream_1block(crypto::chacha20::KeyView key, std::uint32_t counter,
                   crypto::chacha20::NonceView nonce, std::span<std::byte> data) noexcept {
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
  State x{
      .r0 = S::make_u32(SIGMA[0], SIGMA[1], SIGMA[2], SIGMA[3]),
      .r1 = S::load(key.data()),
      .r2 = S::load(key.data() + 16),
      .r3 = S::load(nonce.data()),
  };
  WipeGuard guard{x};

  for (int round = 0; round < 10; ++round) {
    quarter_round(x.r0, x.r1, x.r2, x.r3);

    x.r1 = S::template rotate_lanes_u32<1>(x.r1);
    x.r2 = S::template rotate_lanes_u32<2>(x.r2);
    x.r3 = S::template rotate_lanes_u32<3>(x.r3);

    quarter_round(x.r0, x.r1, x.r2, x.r3);

    x.r1 = S::template rotate_lanes_u32<-1>(x.r1);
    x.r2 = S::template rotate_lanes_u32<-2>(x.r2);
    x.r3 = S::template rotate_lanes_u32<-3>(x.r3);
  }

  S::store(out.data(), x.r0);
  S::store(out.data() + 16, x.r3);
}

template void stream_4blocks<false>(crypto::chacha20::KeyView, std::uint32_t&,
                                    crypto::chacha20::NonceView, std::span<std::byte>&) noexcept;
template void stream_4blocks<true>(crypto::chacha20::KeyView, std::uint32_t&,
                                   crypto::chacha20::NonceView, std::span<std::byte>&) noexcept;
template void stream_1block<false>(crypto::chacha20::KeyView, std::uint32_t,
                                   crypto::chacha20::NonceView, std::span<std::byte>) noexcept;
template void stream_1block<true>(crypto::chacha20::KeyView, std::uint32_t,
                                  crypto::chacha20::NonceView, std::span<std::byte>) noexcept;
}  // namespace KLIB_NAMESPACE::crypto::detail::chacha20::sse
#endif
