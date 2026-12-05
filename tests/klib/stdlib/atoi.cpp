#include <stdlib.h>

#include <limits>

#include "ktest.hpp"

namespace ktest {
KTEST(Atoi, parses_decimal_numbers) {
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("0"), 0);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("42"), 42);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("-42"), -42);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("+7"), 7);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("2147483647"), 2147483647);
  KEXPECT_EQ(KLIB_NAMESPACE::atol("-123456789"), -123456789L);
  KEXPECT_EQ(KLIB_NAMESPACE::atoll("9876543210"), 9876543210LL);
}

KTEST(Atoi, skips_leading_whitespace_only) {
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("   12"), 12);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("\t\n\v\f\r 34"), 34);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi(" - 5"), 0);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("--5"), 0);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("+-5"), 0);
}

KTEST(Atoi, stops_at_the_first_non_digit) {
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("123abc"), 123);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("12 34"), 12);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("0x1F"), 0);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("abc"), 0);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi(""), 0);
  KEXPECT_EQ(KLIB_NAMESPACE::atoi("3.99"), 3);
}

KTEST(Atoll, reaches_both_limits) {
  KEXPECT_EQ(KLIB_NAMESPACE::atoll("9223372036854775807"), std::numeric_limits<long long>::max());
  KEXPECT_EQ(KLIB_NAMESPACE::atoll("-9223372036854775808"), std::numeric_limits<long long>::min());
}
}  // namespace ktest
