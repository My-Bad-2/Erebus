#include <macros/compiler.h>

#include <macros/ktest.hpp>

import std;
import erebus.base;
import erebus.ktest;

namespace {
// Shared by the CPUs of the multi-CPU test below.
constinit KLIB_NAMESPACE::BmiWord g_word{0};
std::atomic<std::uint64_t> g_seen{0};
std::atomic<std::uint32_t> g_duplicates{0};
}  // namespace

KTEST(BmiWord, starts_all_free) {
  KLIB_NAMESPACE::BmiWord word;
  KEXPECT(word.is_empty());
  KEXPECT(!(word.is_full()));
  KEXPECT_EQ(word.free_count(), 64u);
}

KTEST(BmiWord, acquire_first_free_takes_lowest_slots) {
  KLIB_NAMESPACE::BmiWord word;
  for (std::uint32_t i = 0; i < 64; ++i) {
    KEXPECT_EQ(word.acquire_first_free(), i);
  }

  KEXPECT(word.is_full());
  KEXPECT_EQ(word.acquire_first_free(), 64u);

  word.release_bit(17);
  KEXPECT_EQ(word.acquire_first_free(), 17u);
}

KTEST(BmiWord, acquire_specific) {
  KLIB_NAMESPACE::BmiWord word;
  KEXPECT(word.acquire_specific(5));
  KEXPECT(!(word.acquire_specific(5)));
  KEXPECT_EQ(word.snapshot(), ~(std::uint64_t{1} << 5));
}

KTEST(BmiWord, acquire_contiguous_finds_the_lowest_run) {
  // Free: bits 2-3, 10-14, 40-63.
  KLIB_NAMESPACE::BmiWord word{0b11ul << 2 | 0b11111ul << 10 | (~0ul << 40)};

  KEXPECT_EQ(word.acquire_contiguous(2), 2u);
  KEXPECT_EQ(word.acquire_contiguous(5), 10u);
  KEXPECT_EQ(word.acquire_contiguous(3), 40u);
  KEXPECT_EQ(word.acquire_contiguous(21), 43u);
  KEXPECT_EQ(word.acquire_contiguous(1), 64u);
}

KTEST(BmiWord, acquire_contiguous_every_length) {
  for (std::uint32_t count = 1; count <= 64; ++count) {
    KLIB_NAMESPACE::BmiWord word;
    KEXPECT_EQ(word.acquire_contiguous(count), 0u);
    KEXPECT_EQ(std::popcount(~word.snapshot()), static_cast<int>(count));

    word.release_contiguous(0, count);
    KEXPECT(word.is_empty());
  }
}

KTEST(BmiWord, acquire_contiguous_skips_short_runs) {
  // Runs of 3 everywhere, separated by one taken slot.
  std::uint64_t mask = 0;
  for (int i = 0; i + 3 <= 64; i += 4) {
    mask |= 0b111ul << i;
  }

  KLIB_NAMESPACE::BmiWord word{mask};
  KEXPECT_EQ(word.acquire_contiguous(4), 64u);
  KEXPECT_EQ(word.acquire_contiguous(3), 0u);
  KEXPECT_EQ(word.acquire_contiguous(3), 4u);
}

// Every CPU grabs slots until none are left, a few rounds over: no slot may go to two of them.
KTEST_ALL_CPUS(BmiWord, hands_each_slot_out_once_under_contention, cpu) {
  for (int round = 0; round < 200; ++round) {
    if (cpu == 0) {
      g_word.reset();
      g_seen.store(0, std::memory_order_relaxed);
    }
    ktest::sync_cpus();

    for (std::uint32_t idx = g_word.acquire_first_free(); idx != 64;
         idx = g_word.acquire_first_free()) {
      std::uint64_t bit = std::uint64_t{1} << idx;
      if ((g_seen.fetch_or(bit, std::memory_order_relaxed) & bit) != 0) {
        g_duplicates.fetch_add(1, std::memory_order_relaxed);
      }
    }
    ktest::sync_cpus();

    if (cpu == 0) {
      KEXPECT_EQ(g_seen.load(), ~0ul);
    }
  }

  KEXPECT_EQ(g_duplicates.load(), 0u);
}
