#include <crypto/siphash.hpp>

#include "hex.hpp"
#include "ktest.hpp"

// Official Aumasson & Bernstein reference test vectors (key = 00..0f, msg = 00..(len-1)).
namespace ktest::crypto {
namespace {
using KLIB_NAMESPACE::crypto::SipHash13;
using KLIB_NAMESPACE::crypto::SipHash24;

[[nodiscard]] SipHash24::Key ref_key() noexcept {
  const auto seq = counting(SipHash24::KEY_BYTES);
  SipHash24::Key key{};
  for (std::size_t i = 0; i < key.size(); ++i) {
    key[i] = seq[i];
  }
  return key;
}

template <typename Hash>
[[nodiscard]] Hex digest64(std::span<const std::byte> in) noexcept {
  const auto key = ref_key();
  const auto out = Hash::template hash<Hash::DIGEST64_BYTES>(in, key);
  return Hex{out};
}

template <typename Hash>
[[nodiscard]] Hex digest128(std::span<const std::byte> in) noexcept {
  const auto key = ref_key();
  const auto out = Hash::template hash<Hash::DIGEST128_BYTES>(in, key);
  return Hex{out};
}
}  // namespace

KTEST(SipHash, matches_reference_2_4_64) {
  KEXPECT_STREQ(digest64<SipHash24>({}), "310e0edd47db6f72");
  KEXPECT_STREQ(digest64<SipHash24>(counting(1)), "fd67dc93c539f874");
  KEXPECT_STREQ(digest64<SipHash24>(counting(7)), "37d1018bf50002ab");
  KEXPECT_STREQ(digest64<SipHash24>(counting(8)), "6224939a79f5f593");
  KEXPECT_STREQ(digest64<SipHash24>(counting(15)), "e545be4961ca29a1");
  KEXPECT_STREQ(digest64<SipHash24>(counting(63)), "724506eb4c328a95");

  const auto key = ref_key();
  KEXPECT_EQ(SipHash24::hash64(key, counting(15)), 0xa129ca6149be45e5ul);
}

KTEST(SipHash, matches_reference_2_4_128) {
  KEXPECT_STREQ(digest128<SipHash24>({}), "a3817f04ba25a8e66df67214c7550293");
  KEXPECT_STREQ(digest128<SipHash24>(counting(15)), "5493e99933b0a8117e08ec0f97cfc3d9");
  KEXPECT_STREQ(digest128<SipHash24>(counting(63)), "5150d1772f50834a503e069a973fbd7c");
}

KTEST(SipHash, matches_reference_1_3) {
  KEXPECT_STREQ(digest64<SipHash13>({}), "dcc40f055801acab");
  KEXPECT_STREQ(digest64<SipHash13>(counting(15)), "5699512a6dd820d3");
  KEXPECT_STREQ(digest128<SipHash13>({}), "e77ebcb22788a5befd62db6add303001");
  KEXPECT_STREQ(digest128<SipHash13>(counting(15)), "c17e5505b2bd526c2921cdec1e7e0109");
}

KTEST(SipHash, streaming_matches_one_shot_across_all_splits) {
  const auto key = ref_key();
  const auto data = counting(64);
  const std::uint64_t expected64 = SipHash24::hash64(key, data);
  const auto expected128 = SipHash24::hash128(key, data);

  for (std::size_t split = 0; split <= data.size(); ++split) {
    SipHash24 s64{key, SipHash24::OutputMode::Bits64};
    s64.update(data.first(split));
    s64.update(data.subspan(split));
    KREQUIRE_EQ(s64.finalize64(), expected64);

    SipHash24 s128{key, SipHash24::OutputMode::Bits128};
    s128.update(data.first(split));
    s128.update(data.subspan(split));
    KREQUIRE_STREQ(Hex{s128.finalize128()}, Hex{expected128});
  }
}

KTEST(SipHash, a_copy_finalizes_a_snapshot) {
  const auto key = ref_key();
  SipHash24 running{key};
  running.update(bytes_of("ab"));
  SipHash24 snapshot = running;
  running.update(bytes_of("c"));

  KEXPECT_EQ(snapshot.finalize64(), SipHash24::hash64(key, bytes_of("ab")));
  KEXPECT_EQ(running.finalize64(), SipHash24::hash64(key, bytes_of("abc")));
}
}  // namespace ktest::crypto
