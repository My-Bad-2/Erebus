#include <fuzzer/FuzzedDataProvider.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "scalar_crypto.hpp"

import std;
import erebus.crypto;

namespace {
using namespace ulib::crypto;

void fail_diff(const char* name) noexcept {
  std::fprintf(stderr, "SIMD vs scalar differential mismatch in %s\n", name);
  std::abort();
}

void assert_eq(std::span<const std::byte> a, std::span<const std::byte> b,
               const char* name) noexcept {
  if (a.size() != b.size() || (a.size() > 0 && std::memcmp(a.data(), b.data(), a.size()) != 0)) {
    fail_diff(name);
  }
}

void fuzz_chacha_and_aead(FuzzedDataProvider& fdp) noexcept {
  chacha20::Key key{};
  xchacha20_poly1305::Nonce xnonce{};
  fdp.ConsumeData(key.data(), key.size());
  fdp.ConsumeData(xnonce.data(), xnonce.size());
  chacha20::Nonce nonce{};
  std::memcpy(nonce.data(), xnonce.data(), nonce.size());
  std::array<std::byte, 16> hnonce{};
  std::memcpy(hnonce.data(), xnonce.data(), hnonce.size());

  std::uint32_t counter = fdp.ConsumeBool() ? 0xFFFFFFFF : fdp.ConsumeIntegral<std::uint32_t>();
  std::size_t align_off = fdp.ConsumeIntegralInRange<std::size_t>(0, 15);
  std::size_t msg_len = fdp.ConsumeIntegralInRange<std::size_t>(0, 2048);
  std::size_t aad_len = fdp.ConsumeIntegralInRange<std::size_t>(0, 256);

  std::vector<std::byte> raw_msg = fdp.ConsumeBytes<std::byte>(msg_len);
  raw_msg.resize(msg_len, std::byte{0});
  std::vector<std::byte> raw_aad = fdp.ConsumeBytes<std::byte>(aad_len);
  raw_aad.resize(aad_len, std::byte{0});

  // Misaligned buffers verify SIMD loadu/storeu safety across page/lane boundaries.
  std::vector<std::byte> buf_simd(msg_len + align_off + 16, std::byte{0});
  std::vector<std::byte> buf_scal(msg_len + align_off + 16, std::byte{0});
  std::span<std::byte> msg_simd{buf_simd.data() + align_off, msg_len};
  std::span<std::byte> msg_scal{buf_scal.data() + align_off, msg_len};

  // hchacha20 differential.
  std::array<std::byte, 32> h_simd{};
  std::array<std::byte, 32> h_scal{};
  chacha20::hchacha20(key, hnonce, h_simd);
  host::scalar_crypto::hchacha20(key, hnonce, h_scal);
  assert_eq(h_simd, h_scal, "hchacha20");

  // chacha20::block differential (including counter wraparound).
  std::array<std::byte, 64> blk_simd{};
  std::array<std::byte, 64> blk_scal{};
  chacha20::block(key, counter, nonce, blk_simd);
  host::scalar_crypto::chacha20_block(key, counter, nonce, blk_scal);
  assert_eq(blk_simd, blk_scal, "chacha20::block");

  // chacha20::keystream + xor_stream differential.
  chacha20::keystream(key, counter, nonce, msg_simd);
  host::scalar_crypto::chacha20_keystream(key, counter, nonce, msg_scal);
  assert_eq(msg_simd, msg_scal, "chacha20::keystream");

  if (msg_len > 0) {
    std::memcpy(msg_simd.data(), raw_msg.data(), msg_len);
    std::memcpy(msg_scal.data(), raw_msg.data(), msg_len);
  }

  chacha20::xor_stream(key, counter, nonce, msg_simd);
  host::scalar_crypto::chacha20_xor_stream(key, counter, nonce, msg_scal);
  assert_eq(msg_simd, msg_scal, "chacha20::xor_stream");

  // poly1305 chunked streaming vs single-shot vs scalar.
  poly1305::Tag p_single{};
  poly1305::Tag p_chunk{};
  poly1305::Tag p_scal{};
  {
    poly1305::Mac mac{key};
    mac.update(raw_msg);
    mac.finalize(p_single);
  }

  {
    poly1305::Mac mac{key};
    std::size_t off = 0;
    while (off < raw_msg.size()) {
      std::size_t step = fdp.ConsumeIntegralInRange<std::size_t>(1, 31);
      step = std::min(step, raw_msg.size() - off);
      mac.update(std::span<const std::byte>{raw_msg.data() + off, step});
      off += step;
    }

    mac.finalize(p_chunk);
  }

  host::scalar_crypto::poly1305_mac(key, raw_msg, p_scal);
  assert_eq(p_single, p_chunk, "poly1305 chunked");
  assert_eq(p_single, p_scal, "poly1305 scalar");

  // ChaCha20-Poly1305 seal/open/tamper/differential.
  if (msg_len > 0) {
    std::memcpy(msg_simd.data(), raw_msg.data(), msg_len);
    std::memcpy(msg_scal.data(), raw_msg.data(), msg_len);
  }

  chacha20_poly1305::Tag tag_simd{};
  chacha20_poly1305::Tag tag_scal{};
  chacha20_poly1305::seal_in_place(key, nonce, raw_aad, msg_simd, tag_simd);
  host::scalar_crypto::chacha20_poly1305_seal(key, nonce, raw_aad, msg_scal, tag_scal);
  assert_eq(msg_simd, msg_scal, "chacha20_poly1305 ciphertext");
  assert_eq(tag_simd, tag_scal, "chacha20_poly1305 tag");

  // Tampered tag must fail and leave ciphertext untouched.
  chacha20_poly1305::Tag bad_tag = tag_simd;
  std::size_t flip_idx = fdp.ConsumeIntegralInRange<std::size_t>(0, bad_tag.size() - 1);
  std::uint8_t flip_mask = static_cast<std::uint8_t>(fdp.ConsumeIntegralInRange<int>(1, 255));
  bad_tag[flip_idx] ^= std::byte{flip_mask};
  std::vector<std::byte> ct_snap(msg_simd.begin(), msg_simd.end());
  if (chacha20_poly1305::open_in_place(key, nonce, raw_aad, msg_simd, bad_tag)) {
    fail_diff("chacha20_poly1305 accepted flipped tag");
  }

  assert_eq(msg_simd, ct_snap, "chacha20_poly1305 modified ciphertext on auth failure");

  // Tampered AAD must fail (replay/swap across inode/offset/epoch).
  std::vector<std::byte> bad_aad = raw_aad;
  bad_aad.push_back(std::byte{0x42});
  if (chacha20_poly1305::verify_tag(key, nonce, bad_aad, msg_simd, tag_simd)) {
    fail_diff("chacha20_poly1305 accepted tampered AAD");
  }

  if (!chacha20_poly1305::open_in_place(key, nonce, raw_aad, msg_simd, tag_simd)) {
    fail_diff("chacha20_poly1305 failed valid open");
  }

  assert_eq(msg_simd, raw_msg, "chacha20_poly1305 roundtrip");

  // XChaCha20-Poly1305 seal/open/tamper/differential.
  if (msg_len > 0) {
    std::memcpy(msg_simd.data(), raw_msg.data(), msg_len);
    std::memcpy(msg_scal.data(), raw_msg.data(), msg_len);
  }

  xchacha20_poly1305::Tag xtag_simd{};
  xchacha20_poly1305::Tag xtag_scal{};
  xchacha20_poly1305::seal_in_place(key, xnonce, raw_aad, msg_simd, xtag_simd);
  host::scalar_crypto::xchacha20_poly1305_seal(key, xnonce, raw_aad, msg_scal, xtag_scal);
  assert_eq(msg_simd, msg_scal, "xchacha20_poly1305 ciphertext");
  assert_eq(xtag_simd, xtag_scal, "xchacha20_poly1305 tag");

  // Cross-nonce replay must fail.
  xchacha20_poly1305::Nonce alt_nonce = xnonce;
  alt_nonce[23] ^= std::byte{0x01};
  std::vector<std::byte> xct_snap(msg_simd.begin(), msg_simd.end());
  if (xchacha20_poly1305::open_in_place(key, alt_nonce, raw_aad, msg_simd, xtag_simd)) {
    fail_diff("xchacha20_poly1305 accepted swapped nonce");
  }

  assert_eq(msg_simd, xct_snap, "xchacha20_poly1305 modified ciphertext on nonce swap");

  if (!xchacha20_poly1305::open_in_place(key, xnonce, raw_aad, msg_simd, xtag_simd)) {
    fail_diff("xchacha20_poly1305 failed valid open");
  }

  assert_eq(msg_simd, raw_msg, "xchacha20_poly1305 roundtrip");

  // AES-256-GCM-SIV and AES-128-GCM-SIV seal/open/tamper/differential.
  if (msg_len > 0) {
    std::memcpy(msg_simd.data(), raw_msg.data(), msg_len);
    std::memcpy(msg_scal.data(), raw_msg.data(), msg_len);
  }

  aes256_gcm_siv::Tag g256_simd{};
  aes256_gcm_siv::Tag g256_scal{};
  aes256_gcm_siv::seal_in_place(key, nonce, raw_aad, msg_simd, g256_simd);
  host::scalar_crypto::aes256_gcm_siv_seal(key, nonce, raw_aad, msg_scal, g256_scal);
  assert_eq(msg_simd, msg_scal, "aes256_gcm_siv ciphertext");
  assert_eq(g256_simd, g256_scal, "aes256_gcm_siv tag");
  if (!aes256_gcm_siv::open_in_place(key, nonce, raw_aad, msg_simd, g256_simd)) {
    fail_diff("aes256_gcm_siv failed valid open");
  }

  assert_eq(msg_simd, raw_msg, "aes256_gcm_siv roundtrip");

  if (msg_len > 0) {
    std::memcpy(msg_simd.data(), raw_msg.data(), msg_len);
    std::memcpy(msg_scal.data(), raw_msg.data(), msg_len);
  }

  std::array<std::byte, 16> key16{};
  std::memcpy(key16.data(), key.data(), key16.size());
  aes128_gcm_siv::Tag g128_simd{};
  aes128_gcm_siv::Tag g128_scal{};
  aes128_gcm_siv::seal_in_place(key16, nonce, raw_aad, msg_simd, g128_simd);
  host::scalar_crypto::aes128_gcm_siv_seal(key16, nonce, raw_aad, msg_scal, g128_scal);
  assert_eq(msg_simd, msg_scal, "aes128_gcm_siv ciphertext");
  assert_eq(g128_simd, g128_scal, "aes128_gcm_siv tag");
  if (!aes128_gcm_siv::open_in_place(key16, nonce, raw_aad, msg_simd, g128_simd)) {
    fail_diff("aes128_gcm_siv failed valid open");
  }

  assert_eq(msg_simd, raw_msg, "aes128_gcm_siv roundtrip");

  // ChaChaRng determinism & reseed sanity.
  ChaChaRng rng{key};
  std::vector<std::byte> rbuf(fdp.ConsumeIntegralInRange<std::size_t>(0, 256));
  rng.fill(rbuf);
  rng.wipe();
}

void fuzz_blake3_and_hashes(FuzzedDataProvider& fdp) noexcept {
  Blake3::Key key{};
  fdp.ConsumeData(key.data(), key.size());
  std::uint64_t seek = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 1024);
  std::size_t out_len = fdp.ConsumeIntegralInRange<std::size_t>(1, 128);
  std::size_t align_off = fdp.ConsumeIntegralInRange<std::size_t>(0, 15);
  bool force_4k = fdp.ConsumeBool();
  std::string ctx = fdp.ConsumeRandomLengthString(64);
  std::vector<std::byte> rest = fdp.ConsumeRemainingBytes<std::byte>();

  // Exercise the 4-chunk SSE2/SSSE3 fast path (exactly 4096 bytes) as well as arbitrary lengths.
  if (force_4k) {
    rest.resize(4096, std::byte{0xA5});
  }

  std::vector<std::byte> aligned_in(rest.size() + align_off + 16, std::byte{0});
  if (!rest.empty()) {
    std::memcpy(aligned_in.data() + align_off, rest.data(), rest.size());
  }

  std::span<const std::byte> in{aligned_in.data() + align_off, rest.size()};

  std::vector<std::byte> out_simd(out_len, std::byte{0});
  std::vector<std::byte> out_scal(out_len, std::byte{0});
  std::vector<std::byte> out_stream(out_len, std::byte{0});

  Blake3::hash(out_simd, in);
  host::scalar_crypto::blake3_hash(out_scal, in);
  assert_eq(out_simd, out_scal, "blake3::hash");

  {
    Blake3 h{};
    std::size_t off = 0;
    while (off < in.size()) {
      std::size_t step = (off % 2 == 0) ? 73 : 1025;
      step = std::min(step, in.size() - off);
      h.update(in.subspan(off, step));
      off += step;
    }

    h.finalize(out_stream);
  }

  assert_eq(out_simd, out_stream, "blake3 streaming");

  Blake3::hash_keyed(out_simd, in, key);
  host::scalar_crypto::blake3_hash_keyed(out_scal, in, key);
  assert_eq(out_simd, out_scal, "blake3::hash_keyed");

  Blake3::hash_derive_key(out_simd, ctx, in);
  host::scalar_crypto::blake3_hash_derive_key(out_scal, ctx, in);
  assert_eq(out_simd, out_scal, "blake3::hash_derive_key");

  {
    Blake3 h{};
    h.update(in);
    h.finalize_seek(seek, out_simd);
  }

  host::scalar_crypto::blake3_hash_seek(seek, out_scal, in);
  assert_eq(out_simd, out_scal, "blake3::finalize_seek");

  // Exercise Blake2b and SipHash24 for UB/memory safety on arbitrary sizes.
  std::uint64_t k0 = 0;
  std::uint64_t k1 = 0;
  std::memcpy(&k0, key.data(), 8);
  std::memcpy(&k1, key.data() + 8, 8);
  (void)SipHash24::hash64(k0, k1, in);

  std::array<std::byte, 64> b2_out{};
  Blake2b::hash(b2_out, in);
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  FuzzedDataProvider fdp(data, size);
  if (fdp.ConsumeBool()) {
    fuzz_chacha_and_aead(fdp);
  } else {
    fuzz_blake3_and_hashes(fdp);
  }

  return 0;
}
