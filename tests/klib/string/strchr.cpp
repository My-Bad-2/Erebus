#include <cstring>
#include <macros/ktest.hpp>

import std;
import erebus.ktest;

#include "buffers.hpp"

namespace ktest::strings {
namespace {
alignas(64) char g_buffer[BUFFER_BYTES];

// The obvious, byte at a time versions, to hold the real ones up against.
const char* first_of(const char* str, char ch) noexcept {
  for (;; ++str) {
    if (*str == ch) {
      return str;
    }
    if (*str == '\0') {
      return nullptr;
    }
  }
}

const char* last_of(const char* str, char ch) noexcept {
  const char* found = nullptr;
  for (;; ++str) {
    if (*str == ch) {
      found = str;
    }
    if (*str == '\0') {
      return found;
    }
  }
}
}  // namespace

KTEST(Strchr, finds_characters_and_the_terminator) {
  char str[] = "Erebus kernel";
  KEXPECT_EQ(std::strchr(str, 'k'), str + 7);
  KEXPECT_EQ(std::strchr(str, 'e'), str + 2);
  KEXPECT_EQ(std::strchr(str, 'Z'), nullptr);
  KEXPECT_EQ(std::strchr(str, '\0'), str + 13);
  KEXPECT_EQ(std::strrchr(str, 'e'), str + 11);
  KEXPECT_EQ(std::strrchr(str, 'E'), str);
  KEXPECT_EQ(std::strrchr(str, 'Z'), nullptr);
  KEXPECT_EQ(std::strrchr(str, '\0'), str + 13);
}

// A byte before the string that matches, or is zero, borrowed into the first byte of the
// string, which made `ch ^ 1` look like a match and 0x01 like a terminator.
KTEST(Strchr, ignores_the_bytes_before_the_string) {
  for (std::size_t offset = 1; offset < 8; ++offset) {
    char* base = g_buffer + 128;
    char* str = base + offset;

    base[offset - 1] = 'a';
    std::strcpy(str, "`bcd");
    KEXPECT_EQ(std::strchr(str, 'a'), nullptr);

    base[offset - 1] = '\0';
    std::strcpy(str, "\x01x");
    KEXPECT_EQ(std::strchr(str, 'x'), str + 1);
  }
}

// A byte equal to `ch ^ 1` right after a match used to be taken for the last match.
KTEST(Strrchr, is_not_fooled_by_a_neighbour_of_the_match) {
  char* str = g_buffer + 128;
  std::strcpy(str, "xxxxxxbcxxxxxxxxx");
  KEXPECT_EQ(std::strrchr(str, 'b'), str + 6);
}

KTEST(Strchr, agrees_with_a_plain_loop_on_random_strings) {
  Rng rng{1234};
  constexpr char ALPHABET[] = {'`', 'a', 'b', 'c', '\x01'};
  constexpr char WANTED[] = {'`', 'a', 'b', 'c', '\x01', '\0'};

  for (std::uint32_t round = 0; round < 2000; ++round) {
    char* str = g_buffer + 128 + round % 8;
    std::size_t length = round % 41;
    for (std::size_t i = 0; i < length; ++i) {
      str[i] = ALPHABET[rng.below(sizeof(ALPHABET))];
    }
    str[length] = '\0';

    for (char ch : WANTED) {
      KREQUIRE_EQ(static_cast<const char*>(std::strchr(str, ch)), first_of(str, ch));
      KREQUIRE_EQ(static_cast<const char*>(std::strrchr(str, ch)), last_of(str, ch));
    }
  }
}
}  // namespace ktest::strings
