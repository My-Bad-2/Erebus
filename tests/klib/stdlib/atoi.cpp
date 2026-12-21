#include <cstdlib>
#include <macros/ktest.hpp>

import std;
import erebus.ktest;

namespace ktest {
KTEST(Atoi, parses_decimal_numbers) {
  KEXPECT_EQ(std::atoi("0"), 0);
  KEXPECT_EQ(std::atoi("42"), 42);
  KEXPECT_EQ(std::atoi("-42"), -42);
  KEXPECT_EQ(std::atoi("+7"), 7);
  KEXPECT_EQ(std::atoi("2147483647"), 2147483647);
  KEXPECT_EQ(std::atol("-123456789"), -123456789L);
  KEXPECT_EQ(std::atoll("9876543210"), 9876543210LL);
}

KTEST(Atoi, skips_leading_whitespace_only) {
  KEXPECT_EQ(std::atoi("   12"), 12);
  KEXPECT_EQ(std::atoi("\t\n\v\f\r 34"), 34);
  KEXPECT_EQ(std::atoi(" - 5"), 0);
  KEXPECT_EQ(std::atoi("--5"), 0);
  KEXPECT_EQ(std::atoi("+-5"), 0);
}

KTEST(Atoi, stops_at_the_first_non_digit) {
  KEXPECT_EQ(std::atoi("123abc"), 123);
  KEXPECT_EQ(std::atoi("12 34"), 12);
  KEXPECT_EQ(std::atoi("0x1F"), 0);
  KEXPECT_EQ(std::atoi("abc"), 0);
  KEXPECT_EQ(std::atoi(""), 0);
  KEXPECT_EQ(std::atoi("3.99"), 3);
}

KTEST(Atoll, reaches_both_limits) {
  KEXPECT_EQ(std::atoll("9223372036854775807"), std::numeric_limits<long long>::max());
  KEXPECT_EQ(std::atoll("-9223372036854775808"), std::numeric_limits<long long>::min());
}
}  // namespace ktest
