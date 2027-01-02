#include <cstdio>
#include <cstdlib>
#include <cstring>

import std;
import erebus.hash;
import erebus.simd;

namespace {
namespace h = ulib::hash;
namespace isa = ulib::simd::isa;

constexpr std::uint32_t kPrime32_1 = 0x9E3779B1u;
constexpr std::uint64_t kPrime64_1 = 0x9E3779B185EBCA87ull;

int g_checks = 0;

void fail(const char* msg, const char* file, int line) noexcept {
  std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, msg);
  std::exit(1);
}

#define CHECK(cond)                               \
  do {                                            \
    if (!(cond)) fail(#cond, __FILE__, __LINE__); \
    ++g_checks;                                   \
  } while (0)

struct RefVec {
  std::size_t len;
  std::uint32_t xxh32_s0;
  std::uint32_t xxh32_p1;
  std::uint64_t xxh64_s0;
  std::uint64_t xxh64_p32;
  std::uint64_t xxh64_p64;
  std::uint64_t xxh3_64_s0;
  std::uint64_t xxh3_64_p32;
  std::uint64_t xxh3_64_p64;
  h::Hash128 xxh3_128_s0;
  h::Hash128 xxh3_128_p32;
  h::Hash128 xxh3_128_p64;
};

constexpr std::array<RefVec, 20> kRefVecs = {{
    {0,
     0x02CC5D05u,
     0x36B78AE7u,
     0xEF46DB3751D8E999ull,
     0xAC75FDA2929B17EFull,
     0x6EC6D05F61C7E7A7ull,
     0x2D06800538D394C2ull,
     0xF702CA3814DE2125ull,
     0x07F70F819703314Dull,
     {0x6001C324468D497Full, 0x99AA06D3014798D8ull},
     {0x5444F7869C671AB0ull, 0x92220AE55E14AB50ull},
     {0xF9ECE1036ECBB2EDull, 0x45EF6DDC7AFB225Aull}},
    {1,
     0xCF65B03Eu,
     0xB4545AA4u,
     0xE934A84ADB052768ull,
     0x5014607643A9B4C3ull,
     0x60508B0CED72C717ull,
     0xC44BDFF4074EECDBull,
     0xB53D5557E7F76F8Dull,
     0x719AE0FC4EB5DB08ull,
     {0xC44BDFF4074EECDBull, 0xA6CD5E9392000F6Aull},
     {0xB53D5557E7F76F8Dull, 0x89B99554BA22467Cull},
     {0x719AE0FC4EB5DB08ull, 0xCDD5FBBA588C5DA7ull}},
    {3,
     0xFACE17F7u,
     0x0ABCFDA0u,
     0x0581F182EF7C8CD3ull,
     0x5FAE3BE44D93FE01ull,
     0x486FB47DF2620065ull,
     0x464C489743EDD176ull,
     0x89FC55690B613C12ull,
     0x46E1A7CEDC50907Bull,
     {0x464C489743EDD176ull, 0x9B9AB52B06949625ull},
     {0x89FC55690B613C12ull, 0x148B2C30FEE2EAF0ull},
     {0x46E1A7CEDC50907Bull, 0x96F2AEA4C5DB15EDull}},
    {4,
     0x21409CBEu,
     0x962218F9u,
     0x36415A4696843309ull,
     0x1881C9A6E4A49FC0ull,
     0xDD9880710A63325Bull,
     0x6AAD6F469EC97EFBull,
     0xD9E82B1A1CAB3FA3ull,
     0xEB6B417445269D04ull,
     {0x871240295960807Cull, 0x0822D2F6BDBFFAA3ull},
     {0xD3ED769F644B2DAAull, 0xAE64604A2DF0C62Cull},
     {0x8CEE14DD48E78ACCull, 0xDF14219EB082606Aull}},
    {8,
     0x1A2B9746u,
     0x405EF352u,
     0x2945E01783D4045Aull,
     0x79335BD73043C7C2ull,
     0xC187B7559B902063ull,
     0x584157F5936DBF37ull,
     0x4D385DFAC8981B5Aull,
     0xA2E27F2446FA5B9Bull,
     {0xD50FBD835D20A873ull, 0xF10262C0ECDBC450ull},
     {0xD1A6605664AEF3B7ull, 0xE94EDD242CEE3C26ull},
     {0x15466AF198B71ED3ull, 0x3A05B6BF7FBBDFDFull}},
    {9,
     0x9E1D646Au,
     0x8680F31Fu,
     0xDB889E28A97554B9ull,
     0x53CC931BC40A0710ull,
     0x9A920E23A22973E8ull,
     0x79AF912084125C24ull,
     0xD910C6A780CD6EB8ull,
     0x5F87046BBA23BBFAull,
     {0xF806C436264B8A12ull, 0xB1015A4AA56CBADBull},
     {0xFBB9A04DB938BED5ull, 0xB75A85298E983E4Aull},
     {0x04E6AA3D42CAEB0Dull, 0xFD1466AA468D2F4Eull}},
    {16,
     0x2FE9860Eu,
     0xC2087506u,
     0xDE0708B61082E7B5ull,
     0x408D85A54BB9B8DEull,
     0x4A2E674A953467BFull,
     0xCA794232E8A5622Bull,
     0x1183A0177959E604ull,
     0x37236D3DFAA942ADull,
     {0xB09A95EB330EAD28ull, 0x9C104032BBB2B16Eull},
     {0xEEFE34D0D3092A66ull, 0x33BE2E3F20FA2B7Dull},
     {0xCC837BB7F4A5C47Cull, 0x01631E2E6F8923D5ull}},
    {17,
     0x0E17BD6Au,
     0xE99B5D25u,
     0x2817DBC7D1584BCEull,
     0xF5D4541840701503ull,
     0xDFE73B5F1E1D9721ull,
     0xA3937DA8DE6B2772ull,
     0xBAAA9E2667755F16ull,
     0x6085012AD697E186ull,
     {0xF75E3E2FE26F1C26ull, 0xC4CDCE6617100FBEull},
     {0x2BF39E180B4C18D8ull, 0xD56534699AFFFEFDull},
     {0x74CB369B1F8EE297ull, 0x5A06A78DD46CCA3Cull}},
    {31,
     0x17AABAD1u,
     0xAFA9F2FAu,
     0xC244C8BC578BE162ull,
     0x74F40B87104654B0ull,
     0x990BF30D8C7C50F1ull,
     0xE63E4C23598F3D28ull,
     0xC23267C887BC3CDCull,
     0x3E5E69872A2C0F9Bull,
     {0x9BA1F6A9803CBA47ull, 0x4E1167049616125Cull},
     {0x5CB70E625C117AFDull, 0x6D4B1588897CFFA1ull},
     {0xE75610599C76B5F1ull, 0x1214EA6602786EE4ull}},
    {32,
     0x3E026691u,
     0x0D6B5CBBu,
     0x37D1C1F28CF1A5BAull,
     0x21BFF30587411B57ull,
     0xC1C1CE271DD0749Cull,
     0xF8584804B50DD738ull,
     0x973C9F02ACAFC9C0ull,
     0x6FA533AEFC2B1E62ull,
     {0x4A18DD392294ED3Full, 0x891A35DCF6E6FFECull},
     {0x015AA5ADE29DD449ull, 0xBD4BE293D1D17FD3ull},
     {0x2340D6339F261CC9ull, 0xDB7F4B1B56E76C17ull}},
    {33,
     0x9A19DC67u,
     0xE0A22895u,
     0xB829A4DCCCF4AE36ull,
     0xC0E1A2E3256B1614ull,
     0xB81F26E8594DC3F4ull,
     0xB7F58272D1B54FB8ull,
     0x17FDDCEA24DDB8B6ull,
     0x8EC20FD5F1EB3E03ull,
     {0xE6AB84FDD4D7C3EDull, 0xEE2228AEF1CE746Dull},
     {0x1037F6BF6D6E79A3ull, 0xFE6C4B63A0C3B33Aull},
     {0xE678432A1C6F8854ull, 0xE06DA8CC51D2D920ull}},
    {64,
     0x51C28549u,
     0xDF84FB2Au,
     0x06F0D709EE1DE362ull,
     0x2D4AB7C966A2C4A2ull,
     0x89486AC95D76BE67ull,
     0x0214928487DC0A85ull,
     0xF5D21BDFB3B8B42Eull,
     0xB7F5A68A384003D8ull,
     {0x69BB9E8FA0E25982ull, 0x1EB3D4B90E88B8EDull},
     {0x88727B70C1BB1155ull, 0xA8241E284C6FBF16ull},
     {0x2D538F43D83E05C5ull, 0x8CE8F5AA0A930914ull}},
    {128,
     0xFD561325u,
     0x60632CBCu,
     0xB6A8A87F033467B8ull,
     0x395F662ADF26BDD0ull,
     0x65E631F705838671ull,
     0x434ED2740D055223ull,
     0xDF564AF90B47502Bull,
     0x5D2EF6A6CDE86F07ull,
     {0x06D48248F08BD4C6ull, 0x57373850CF03BDC2ull},
     {0x1F59F23B795A6E03ull, 0x2BCF4D9546556262ull},
     {0xFF5CB9EE2B466B1Cull, 0x2152AB664AA287D2ull}},
    {129,
     0xA49A108Fu,
     0x5C49EFF8u,
     0x98B2DD9446B68C37ull,
     0xFBC8306E515451C6ull,
     0x4124EE2CFBFDC0DAull,
     0x0198606636764470ull,
     0xBB76BBFC7ECF8A8Aull,
     0x11CE4FEFC792F5E3ull,
     {0xCE4C0F21DE9642AEull, 0x94CA7614B486A9DEull},
     {0xAAA58AB3A23378D6ull, 0xFD5F24E3CAABD0CFull},
     {0xA3829B21461DFE02ull, 0xD461E6BA205B0AC8ull}},
    {240,
     0x942E2E43u,
     0x30450F89u,
     0x585ED6DD17ED46D0ull,
     0x53480C65E6F17CA6ull,
     0x9507267E04E815DDull,
     0x0976DEA60149760Aull,
     0xC8FA7346E30291FAull,
     0xE897DFF479EBBCA4ull,
     {0x02DF0C52EEAB0748ull, 0x30FDD0A3C6F70F7Eull},
     {0xBCB2F17358771C5Dull, 0xA54D811CC2D4DE0Cull},
     {0x5A352E248E6A800Eull, 0x85E19CA2CA15A0B5ull}},
    {241,
     0x499A8360u,
     0x1AAF2AA7u,
     0x1FF7C2F35822FA2Cull,
     0x433C276426B4124Dull,
     0x6F28CDBBE10A07C3ull,
     0xBD04128DAF20BB6Eull,
     0xABBE62FCBA399683ull,
     0xAF7964288A06A0B0ull,
     {0xBD04128DAF20BB6Eull, 0x6C9A3814FB4DF6D9ull},
     {0xABBE62FCBA399683ull, 0x30C7A405F1E0B114ull},
     {0xAF7964288A06A0B0ull, 0x6329ABB1334BBD89ull}},
    {256,
     0x056918F0u,
     0x906F7860u,
     0x83F0ED8A07792F54ull,
     0x2422389D005C93D6ull,
     0x3511AB0E3F8FFDCAull,
     0x0E7794CF5AD52230ull,
     0x5C84F5FDB48EBC66ull,
     0x866EEB00B3A15256ull,
     {0x0E7794CF5AD52230ull, 0x8F6FACA9566D4FC1ull},
     {0x5C84F5FDB48EBC66ull, 0x08CCEF213D9972CEull},
     {0x866EEB00B3A15256ull, 0x664945CCB681D0D7ull}},
    {512,
     0x398542D5u,
     0xEA47738Du,
     0x1D801BA1A75563C6ull,
     0xB9F80694346C5B57ull,
     0x0681915FE6F897DCull,
     0x753C8BA07DC9BE1Full,
     0x0AF2C4833F9F96B3ull,
     0x77A94DBF2B723F00ull,
     {0x753C8BA07DC9BE1Full, 0x3737BB8F5F207435ull},
     {0x0AF2C4833F9F96B3ull, 0x9333C73BDE0B503Cull},
     {0x77A94DBF2B723F00ull, 0xF5A8D7A49581EA76ull}},
    {1024,
     0x42A39DA4u,
     0x686D63F6u,
     0x48F6A1F7DAF6C49Cull,
     0x2F6D8973B6064F27ull,
     0x0B49452A3757A919ull,
     0xFB3D833D4298BFE5ull,
     0xE61363D79B2735E5ull,
     0xBF9EDA6CC6A749BAull,
     {0xFB3D833D4298BFE5ull, 0x6965113BBB291D5Aull},
     {0xE61363D79B2735E5ull, 0xEE7A5FA1CDDD3684ull},
     {0xBF9EDA6CC6A749BAull, 0xBA20D45807ABFDFFull}},
    {2243,
     0xA33FDC8Fu,
     0x2FA49E0Eu,
     0xA887A9F98F6C5C1Eull,
     0x67E7D66342C816C3ull,
     0xB9DA39C4AF2FC1A2ull,
     0x434B97AE06E3228Full,
     0x4B7A9B3E6BB6217Bull,
     0xF76CEB4F5883D02Bull,
     {0x434B97AE06E3228Full, 0x4A5347B7BCBEEA47ull},
     {0x4B7A9B3E6BB6217Bull, 0xC2A097517E9C9A0Cull},
     {0xF76CEB4F5883D02Bull, 0xA06602493835A621ull}},
}};

struct SecretVec {
  std::size_t slen;
  std::size_t len;
  std::uint64_t h64;
  h::Hash128 h128;
};

constexpr std::array<SecretVec, 21> kSecretVecs = {{
    {136, 0, 0x4BC7A43F59A6A9DAull, {0x58859DACA1169486ull, 0x91F66D8C20785381ull}},
    {136, 16, 0xA624EFEA0F4F6AACull, {0x5D7D9E28ED9D2B87ull, 0x4C5DDE6809594447ull}},
    {136, 128, 0x0D969F9071D448E5ull, {0x0CAA15DB143BFA94ull, 0x4C63083F89566F8Dull}},
    {136, 240, 0xFC660D52693205BCull, {0x5BF5F25D2F0C325Eull, 0x7EFA5396C526B595ull}},
    {136, 241, 0x819E9921FB7F2A0Dull, {0x819E9921FB7F2A0Dull, 0xC4EA9EBB171A94C2ull}},
    {136, 1024, 0xC1306489E5DE5D9Eull, {0xC1306489E5DE5D9Eull, 0x32E96A362781610Eull}},
    {136, 2243, 0x36F817AD1B92EC54ull, {0x36F817AD1B92EC54ull, 0x4F3F9CCA4E2E2541ull}},
    {192, 0, 0x4BC7A43F59A6A9DAull, {0x58859DACA1169486ull, 0x91F66D8C20785381ull}},
    {192, 16, 0xA624EFEA0F4F6AACull, {0x5D7D9E28ED9D2B87ull, 0x4C5DDE6809594447ull}},
    {192, 128, 0x0D969F9071D448E5ull, {0x0CAA15DB143BFA94ull, 0x4C63083F89566F8Dull}},
    {192, 240, 0xFC660D52693205BCull, {0x5BF5F25D2F0C325Eull, 0x7EFA5396C526B595ull}},
    {192, 241, 0xDEC2F69E54A54770ull, {0xDEC2F69E54A54770ull, 0x7B1944CC0D923B6Full}},
    {192, 1024, 0x59BCAC5696FE9BD0ull, {0x59BCAC5696FE9BD0ull, 0x9C5A82A9A8337389ull}},
    {192, 2243, 0xDEDFB0543326C7B0ull, {0xDEDFB0543326C7B0ull, 0xF3953145EBD38B47ull}},
    {256, 0, 0x4BC7A43F59A6A9DAull, {0x58859DACA1169486ull, 0x91F66D8C20785381ull}},
    {256, 16, 0xA624EFEA0F4F6AACull, {0x5D7D9E28ED9D2B87ull, 0x4C5DDE6809594447ull}},
    {256, 128, 0x0D969F9071D448E5ull, {0x0CAA15DB143BFA94ull, 0x4C63083F89566F8Dull}},
    {256, 240, 0xFC660D52693205BCull, {0x5BF5F25D2F0C325Eull, 0x7EFA5396C526B595ull}},
    {256, 241, 0x8E24C90E94B3EDFBull, {0x8E24C90E94B3EDFBull, 0xA99EE7482490520Full}},
    {256, 1024, 0xABE81BED713CC622ull, {0xABE81BED713CC622ull, 0xE15DE3CAF1F1C90Eull}},
    {256, 2243, 0xFD0507052BA05750ull, {0xFD0507052BA05750ull, 0x67A28534435AA6E5ull}},
}};

inline std::uint64_t rdtsc() noexcept {
  unsigned lo = 0;
  unsigned hi = 0;
  asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

template <typename Fn>
void bench_one(const char* name, std::size_t size, std::uint32_t mask, Fn&& fn) noexcept {
  isa::ScopedRuntimeMask guard{mask};
  std::size_t iters = size <= 256 ? 200000 : (size <= 4096 ? 50000 : 10000);
  // Warmup
  std::uint64_t sink = 0;
  for (std::size_t i = 0; i < 64; ++i) {
    sink ^= fn();
  }

  auto t0 = std::chrono::steady_clock::now();
  std::uint64_t c0 = rdtsc();
  for (std::size_t i = 0; i < iters; ++i) {
    sink ^= fn();
  }
  std::uint64_t c1 = rdtsc();
  auto t1 = std::chrono::steady_clock::now();
  asm volatile("" : : "r"(sink) : "memory");

  double secs = std::chrono::duration<double>(t1 - t0).count();
  double bytes = static_cast<double>(size) * static_cast<double>(iters);
  double mb_s = (bytes / (1024.0 * 1024.0)) / secs;
  double cpb = static_cast<double>(c1 - c0) / bytes;
  std::printf("  %-26s %8.1f MB/s   %5.2f cyc/B\n", name, mb_s, cpb);
}

void run_benchmarks(std::span<const std::byte> buf) noexcept {
  struct Tier {
    const char* name;
    std::uint32_t mask;
    isa::FeatureBit req;
    bool always;
  };
  const std::array<Tier, 4> tiers = {{
      {"scalar", 0, isa::FeatureBit::None, true},
      {"sse2", isa::bit(isa::FeatureBit::Sse2), isa::FeatureBit::Sse2, false},
      {"avx2", isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2),
       isa::FeatureBit::Avx2, false},
      {"avx512",
       isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2) |
           isa::bit(isa::FeatureBit::Avx512),
       isa::FeatureBit::Avx512, false},
  }};

  std::uint32_t hw = isa::hw_mask();
  std::printf("\nThroughput benchmarks (hw_mask=0x%x):\n", hw);
  for (std::size_t sz :
       {std::size_t{16}, std::size_t{192}, std::size_t{4096}, std::size_t{65536}}) {
    auto s = buf.first(sz);
    std::printf("size = %zu B:\n", sz);
    bench_one("xxh32", sz, hw, [&] { return static_cast<std::uint64_t>(h::xxh32(s)); });
    bench_one("xxh64", sz, hw, [&] { return h::xxh64(s); });
    for (const auto& t : tiers) {
      if (!t.always && (hw & isa::bit(t.req)) == 0) continue;
      char lbl[48];
      std::snprintf(lbl, sizeof(lbl), "xxh3_64 (%s)", t.name);
      bench_one(lbl, sz, t.mask, [&] { return h::xxh3_64(s); });
      std::snprintf(lbl, sizeof(lbl), "xxh3_128 (%s)", t.name);
      bench_one(lbl, sz, t.mask, [&] {
        auto r = h::xxh3_128(s);
        return r.low64 ^ r.high64;
      });
    }
  }
}
}  // namespace

int main() {
  std::uint32_t hw = isa::hw_mask();
  std::printf("host_hash_tests: hw_mask=0x%x\n", hw);

  constexpr std::size_t kBufCap = 65536 + 64;
  std::vector<std::byte> buf(kBufCap);
  std::uint64_t byte_gen = 2654435761ull;
  for (std::size_t i = 0; i < kBufCap; ++i) {
    buf[i] = static_cast<std::byte>(byte_gen >> 56);
    byte_gen *= byte_gen;
  }

  std::vector<std::byte> secret(256);
  std::uint64_t sgen = 0x123456789ABCDEF0ull;
  for (std::size_t i = 0; i < secret.size(); ++i) {
    secret[i] = static_cast<std::byte>(sgen >> 56);
    sgen = sgen * 6364136223846793005ull + 1442695040888963407ull;
  }

  // Canonical vectors
  for (const auto& v : kRefVecs) {
    std::span<const std::byte> data{buf.data(), v.len};
    CHECK(h::xxh32(data, 0) == v.xxh32_s0);
    CHECK(h::xxh32(data, kPrime32_1) == v.xxh32_p1);
    CHECK(h::xxh64(data, 0) == v.xxh64_s0);
    CHECK(h::xxh64(data, kPrime32_1) == v.xxh64_p32);
    CHECK(h::xxh64(data, kPrime64_1) == v.xxh64_p64);
    CHECK(h::xxh3_64(data, 0) == v.xxh3_64_s0);
    CHECK(h::xxh3_64(data, kPrime32_1) == v.xxh3_64_p32);
    CHECK(h::xxh3_64(data, kPrime64_1) == v.xxh3_64_p64);
    CHECK(h::xxh3_128(data, 0) == v.xxh3_128_s0);
    CHECK(h::xxh3_128(data, kPrime32_1) == v.xxh3_128_p32);
    CHECK(h::xxh3_128(data, kPrime64_1) == v.xxh3_128_p64);
  }

  // Custom secrets & error handling (one-shot + multi-block streaming)
  for (const auto& v : kSecretVecs) {
    std::span<const std::byte> data{buf.data(), v.len};
    std::span<const std::byte> sec{secret.data(), v.slen};
    auto r64 = h::xxh3_64_with_secret(data, sec);
    auto r128 = h::xxh3_128_with_secret(data, sec);
    CHECK(r64.has_value() && *r64 == v.h64);
    CHECK(r128.has_value() && *r128 == v.h128);

    auto s64 = h::Xxh3_64::with_secret(sec);
    auto s128 = h::Xxh3_128::with_secret(sec);
    CHECK(s64.has_value() && s128.has_value());
    s64->update(data);
    s128->update(data);
    CHECK(s64->finalize() == v.h64);
    CHECK(s128->finalize() == v.h128);
  }
  for (std::size_t bad : {std::size_t{0}, std::size_t{1}, std::size_t{64}, std::size_t{135}}) {
    std::span<const std::byte> sec{secret.data(), bad};
    CHECK(!h::xxh3_64_with_secret(std::span{buf}.first(16), sec).has_value());
    CHECK(!h::xxh3_128_with_secret(std::span{buf}.first(16), sec).has_value());
  }

  // Null empty
  std::span<const std::byte> empty{static_cast<const std::byte*>(nullptr), 0};
  CHECK(h::xxh32(empty) == 0x02CC5D05u);
  CHECK(h::xxh64(empty) == 0xEF46DB3751D8E999ull);
  CHECK(h::xxh3_64(empty) == 0x2D06800538D394C2ull);
  CHECK(h::xxh3_128(empty) == (h::Hash128{0x6001C324468D497Full, 0x99AA06D3014798D8ull}));

  // Differential SIMD == scalar across all unaligned offsets 0..63
  constexpr std::array<std::size_t, 12> kDiffLens = {
      0, 128, 240, 241, 256, 512, 1024, 1025, 1088, 2048, 2243, 4096,
  };
  const std::array<std::uint32_t, 3> tiers = {
      isa::bit(isa::FeatureBit::Sse2),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2) |
          isa::bit(isa::FeatureBit::Avx512),
  };

  for (std::size_t len : kDiffLens) {
    for (std::size_t off = 0; off < 64; ++off) {
      std::span<const std::byte> data{buf.data() + off, len};
      std::uint64_t ref64 = 0;
      h::Hash128 ref128{};
      {
        isa::ScopedRuntimeMask m{0};
        ref64 = h::xxh3_64(data, kPrime64_1);
        ref128 = h::xxh3_128(data, kPrime64_1);
      }

      for (std::uint32_t tm : tiers) {
        isa::ScopedRuntimeMask m{tm};
        CHECK(h::xxh3_64(data, kPrime64_1) == ref64);
        CHECK(h::xxh3_128(data, kPrime64_1) == ref128);

        h::Xxh3_64 full64{kPrime64_1};
        full64.update(data);
        CHECK(full64.finalize() == ref64);

        h::Xxh3_128 full128{kPrime64_1};
        full128.update(data);
        CHECK(full128.finalize() == ref128);

        h::Xxh3_64 split64{kPrime64_1};
        split64.update(data.first(len / 3));
        split64.update(data.subspan(len / 3));
        CHECK(split64.finalize() == ref64);

        h::Xxh3_128 split128{kPrime64_1};
        split128.update(data.first(len / 3));
        split128.update(data.subspan(len / 3));
        CHECK(split128.finalize() == ref128);
      }
    }
  }

  // Random streaming splits
  std::uint64_t rng = 0xDEADBEEFCAFEBABEull;
  auto next_u64 = [&] {
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * 0x2545F4914F6CDD1Dull;
  };
  for (std::size_t len :
       {std::size_t{241}, std::size_t{1024}, std::size_t{2243}, std::size_t{4096}}) {
    std::span<const std::byte> data{buf.data(), len};
    std::uint32_t r32 = h::xxh32(data, kPrime32_1);
    std::uint64_t r64 = h::xxh64(data, kPrime64_1);
    std::uint64_t r3_64 = h::xxh3_64(data, kPrime64_1);
    h::Hash128 r3_128 = h::xxh3_128(data, kPrime64_1);

    for (int trial = 0; trial < 16; ++trial) {
      h::Xxh32 s32{kPrime32_1};
      h::Xxh64 s64{kPrime64_1};
      h::Xxh3_64 s3_64{kPrime64_1};
      h::Xxh3_128 s3_128{kPrime64_1};

      std::size_t pos = 0;
      while (pos < len) {
        std::size_t take = static_cast<std::size_t>(next_u64() % 300);
        if (take > len - pos) take = len - pos;
        auto chunk = data.subspan(pos, take);
        s32.update(chunk);
        s64.update(chunk);
        s3_64.update(chunk);
        s3_128.update(chunk);
        pos += take;
      }

      CHECK(s32.finalize() == r32);
      CHECK(s64.finalize() == r64);
      CHECK(s3_64.finalize() == r3_64);
      CHECK(s3_128.finalize() == r3_128);
    }
  }

  std::printf("ALL HOST HASH TESTS PASSED (%d checks)\n", g_checks);
  run_benchmarks(std::span{buf}.first(65536));
  return 0;
}