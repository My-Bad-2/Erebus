#include "bench.hpp"

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <avl_tree.hpp>
#include <bmi_word.hpp>
#include <cstddef>
#include <cstdint>
#include <kformat.hpp>
#include <ring_buffer.hpp>
#include <vector.hpp>

#include "ktest.hpp"

namespace ktest {
namespace {
alignas(64) std::byte g_dst[4096];
alignas(64) std::byte g_src[4096];
alignas(64) char g_str_a[520];
alignas(64) char g_str_b[520];
alignas(64) char g_fmt_buf[256];

void init_strings(const std::size_t len) noexcept {
  for (std::size_t i = 0; i < len; ++i) {
    const char c = static_cast<char>('a' + (i % 23));
    g_str_a[i] = c;
    g_str_b[i] = c;
  }
  g_str_a[len] = '\0';
  g_str_b[len] = '\0';
}

struct BenchAvlItem : KLIB_NAMESPACE::AvlNode {
  std::uint32_t key{0};
};

struct BenchAvlTraits {
  [[nodiscard]] static bool less(const BenchAvlItem& a, const BenchAvlItem& b) noexcept {
    return a.key < b.key;
  }
};
}  // namespace

KTEST(BenchKlib, memory_and_string_ops) {
  for (std::size_t i = 0; i < sizeof(g_src); ++i) {
    g_src[i] = static_cast<std::byte>((i * 131 + 17) & 0x7F);
  }
  KLIB_NAMESPACE::memcpy(g_dst, g_src, sizeof(g_src));

  for (const std::size_t sz :
       {std::size_t{32}, std::size_t{128}, std::size_t{1024}, std::size_t{4096}}) {
    char name[48];
    KLIB_NAMESPACE::kprint(name, sizeof(name), "klib.memcpy_{}", sz);
    bench::report(name, 32, sz >= 1024 ? 512 : 2048, [&] {
      void* p = KLIB_NAMESPACE::memcpy(g_dst, g_src, sz);
      bench::do_not_optimize(p);
      bench::clobber_memory();
    });
  }

  for (const std::size_t sz :
       {std::size_t{32}, std::size_t{128}, std::size_t{1024}, std::size_t{4096}}) {
    char name[48];
    KLIB_NAMESPACE::kprint(name, sizeof(name), "klib.memset_{}", sz);
    bench::report(name, 32, sz >= 1024 ? 512 : 2048, [&] {
      void* p = KLIB_NAMESPACE::memset(g_dst, 0x5A, sz);
      bench::do_not_optimize(p);
      bench::clobber_memory();
    });
  }

  for (const std::size_t sz : {std::size_t{128}, std::size_t{1024}}) {
    char name[48];
    KLIB_NAMESPACE::kprint(name, sizeof(name), "klib.memmove_back_{}", sz);
    bench::report(name, 32, sz >= 1024 ? 512 : 2048, [&] {
      void* p = KLIB_NAMESPACE::memmove(g_dst + 16, g_dst, sz);
      bench::do_not_optimize(p);
      bench::clobber_memory();
    });
  }

  KLIB_NAMESPACE::memcpy(g_dst, g_src, 512);
  bench::report("klib.memcmp_64", 32, 2048, [] {
    int r = KLIB_NAMESPACE::memcmp(g_dst, g_src, 64);
    bench::do_not_optimize(r);
  });
  bench::report("klib.memcmp_512", 32, 1024, [] {
    int r = KLIB_NAMESPACE::memcmp(g_dst, g_src, 512);
    bench::do_not_optimize(r);
  });

  bench::report("klib.memchr_128", 32, 2048, [] {
    void* p = KLIB_NAMESPACE::memchr(g_src, 0xFE, 128);
    bench::do_not_optimize(p);
  });

  init_strings(16);
  bench::report("klib.strlen_16", 32, 4096, [] {
    std::size_t n = KLIB_NAMESPACE::strlen(g_str_a);
    bench::do_not_optimize(n);
  });
  init_strings(128);
  bench::report("klib.strlen_128", 32, 2048, [] {
    std::size_t n = KLIB_NAMESPACE::strlen(g_str_a);
    bench::do_not_optimize(n);
  });
  init_strings(512);
  bench::report("klib.strlen_512", 32, 1024, [] {
    std::size_t n = KLIB_NAMESPACE::strlen(g_str_a);
    bench::do_not_optimize(n);
  });

  init_strings(128);
  bench::report("klib.strchr_128", 32, 2048, [] {
    char* p = KLIB_NAMESPACE::strchr(g_str_a, 'z');
    bench::do_not_optimize(p);
  });
  bench::report("klib.strcmp_128", 32, 2048, [] {
    int r = KLIB_NAMESPACE::strcmp(g_str_a, g_str_b);
    bench::do_not_optimize(r);
  });

  init_strings(64);
  bench::report("klib.strcpy_64", 32, 2048, [] {
    char* p = KLIB_NAMESPACE::strcpy(g_str_b, g_str_a);
    bench::do_not_optimize(p);
    bench::clobber_memory();
  });
  bench::report("klib.strcspn_64_4delim", 32, 1024, [] {
    std::size_t n = KLIB_NAMESPACE::strcspn(g_str_a, ":;,=");
    bench::do_not_optimize(n);
  });

  init_strings(256);
  KLIB_NAMESPACE::memcpy(g_str_a + 180, "XYZ123", 6);
  bench::report("klib.strstr_256_6", 32, 1024, [] {
    char* p = KLIB_NAMESPACE::strstr(g_str_a, "XYZ123");
    bench::do_not_optimize(p);
  });
}

KTEST(BenchKlib, stdlib_kformat_and_containers) {
  bench::report("klib.strtol_dec10", 32, 2048, [] {
    char* end = nullptr;
    long v = KLIB_NAMESPACE::strtol("  -1234567890 ", &end, 10);
    bench::do_not_optimize(v);
  });
  bench::report("klib.strtol_hex16", 32, 2048, [] {
    char* end = nullptr;
    long v = KLIB_NAMESPACE::strtol("0x7fff1234abcd", &end, 16);
    bench::do_not_optimize(v);
  });

  std::array<std::uint64_t, 128> unsorted{};
  Rng rng{0x123456789abcdef0ull};
  for (auto& x : unsorted) {
    x = rng.next();
  }
  const auto cmp_u64 = +[](const void* a, const void* b) noexcept -> int {
    const auto va = *static_cast<const std::uint64_t*>(a);
    const auto vb = *static_cast<const std::uint64_t*>(b);
    return va < vb ? -1 : (va > vb ? 1 : 0);
  };
  bench::report("klib.qsort_128_u64", 8, 64, [&] {
    std::array<std::uint64_t, 128> copy = unsorted;
    KLIB_NAMESPACE::qsort(copy.data(), copy.size(), sizeof(std::uint64_t), cmp_u64);
    bench::do_not_optimize(copy[0]);
  });

  std::array<std::uint64_t, 256> sorted{};
  for (std::size_t i = 0; i < sorted.size(); ++i) {
    sorted[i] = i * 3 + 7;
  }
  bench::report("klib.bsearch_256_u64", 32, 1024, [&] {
    const std::uint64_t key = sorted[173];
    void* hit = KLIB_NAMESPACE::bsearch(&key, sorted.data(), sorted.size(), sizeof(key), cmp_u64);
    bench::do_not_optimize(hit);
  });

  bench::report("klib.kformat_int_hex_str", 32, 512, [] {
    std::uint64_t a = 123456789u;
    std::uint64_t b = 0xffff80001234abcdull;
    KLIB_NAMESPACE::kprint(g_fmt_buf, sizeof(g_fmt_buf), "req={} ep={:#x} tag={} ok", a, b, 42);
    bench::do_not_optimize(g_fmt_buf[0]);
    bench::clobber_memory();
  });

  KLIB_NAMESPACE::Vector<std::uint64_t> vec_a;
  KLIB_NAMESPACE::Vector<std::uint64_t> vec_b;
  KREQUIRE(vec_a.resize(64));
  KREQUIRE(vec_b.resize(64));
  bench::report("klib.vector_eq_64", 32, 2048, [&] {
    bool eq = (vec_a == vec_b);
    bench::do_not_optimize(eq);
  });

  KLIB_NAMESPACE::RingDeque<std::uint64_t, 64> dq;
  std::array<std::uint64_t, 16> bulk{};
  for (std::size_t i = 0; i < bulk.size(); ++i) {
    bulk[i] = i;
  }
  bench::report("klib.ring_deque_bulk16", 32, 1024, [&] {
    std::size_t pushed = dq.push_back_bulk(bulk);
    std::size_t popped = dq.pop_front_bulk(bulk);
    bench::do_not_optimize(pushed);
    bench::do_not_optimize(popped);
  });

  std::array<BenchAvlItem, 64> items{};
  KLIB_NAMESPACE::AvlTree<BenchAvlItem, BenchAvlTraits> tree;
  for (std::uint32_t i = 0; i < 64; ++i) {
    items[i].key = i * 2;
    tree.insert(items[i]);
  }
  bench::report("klib.avl_lower_bound_64", 32, 1024, [&] {
    BenchAvlItem* found = tree.lower_bound(
        std::uint32_t{77},
        [](const BenchAvlItem& item, const std::uint32_t k) noexcept { return item.key < k; });
    bench::do_not_optimize(found);
  });
  bench::report("klib.avl_erase_insert_64", 32, 1024, [&] {
    tree.erase(items[27]);
    tree.insert(items[27]);
    bench::clobber_memory();
  });

  KLIB_NAMESPACE::BmiWord word{0xFFFF'FFFF'FFFF'FFFFull};
  bench::report("klib.bmi_acquire_release", 32, 2048, [&] {
    const std::uint32_t bit = word.acquire_first_free();
    if (bit < 64) {
      word.release_bit(bit);
    }
    bench::do_not_optimize(bit);
  });
  KLIB_NAMESPACE::BmiWord busy{0};
  bench::report("klib.bmi_acquire_specific_miss", 32, 2048, [&] {
    bool ok = busy.acquire_specific(3);
    bench::do_not_optimize(ok);
  });
}
}  // namespace ktest
