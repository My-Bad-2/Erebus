#include <cctype>
#include <macros/ktest.hpp>

import std;
import erebus.ktest;

namespace ktest {
namespace {
// The "C" locale's classes, written out plainly. Every function gets every unsigned char value
// and EOF; the bytes from 0x80 up and EOF belong to no class.
[[nodiscard]] constexpr bool in(int c, int lo, int hi) noexcept { return c >= lo && c <= hi; }

[[nodiscard]] constexpr bool lower(int c) noexcept { return in(c, 'a', 'z'); }
[[nodiscard]] constexpr bool upper(int c) noexcept { return in(c, 'A', 'Z'); }
[[nodiscard]] constexpr bool digit(int c) noexcept { return in(c, '0', '9'); }
[[nodiscard]] constexpr bool alpha(int c) noexcept { return lower(c) || upper(c); }
[[nodiscard]] constexpr bool graph(int c) noexcept { return in(c, '!', '~'); }

constexpr int EOF_VALUE = -1;
}  // namespace

KTEST(Ctype, classifies_every_byte_like_the_c_locale) {
  for (int c = EOF_VALUE; c <= 255; ++c) {
    KREQUIRE_EQ(std::islower(c), lower(c));
    KREQUIRE_EQ(std::isupper(c), upper(c));
    KREQUIRE_EQ(std::isdigit(c), digit(c));
    KREQUIRE_EQ(std::isalpha(c), alpha(c));
    KREQUIRE_EQ(std::isalnum(c), alpha(c) || digit(c));
    KREQUIRE_EQ(std::isxdigit(c), digit(c) || in(c, 'a', 'f') || in(c, 'A', 'F'));
    KREQUIRE_EQ(std::isspace(c), c == ' ' || in(c, '\t', '\r'));
    KREQUIRE_EQ(std::isblank(c), c == ' ' || c == '\t');
    KREQUIRE_EQ(std::isprint(c), in(c, ' ', '~'));
    KREQUIRE_EQ(std::isgraph(c), graph(c));
    KREQUIRE_EQ(std::iscntrl(c), in(c, 0, 0x1F) || c == 0x7F);
    KREQUIRE_EQ(std::ispunct(c), graph(c) && !alpha(c) && !digit(c));
  }
}

KTEST(Ctype, converts_case_of_letters_only) {
  for (int c = EOF_VALUE; c <= 255; ++c) {
    KREQUIRE_EQ(std::tolower(c), upper(c) ? c + ('a' - 'A') : c);
    KREQUIRE_EQ(std::toupper(c), lower(c) ? c - ('a' - 'A') : c);
  }
}

KTEST(Ctype, works_in_constant_expressions) {
  static_assert(std::isalpha('q') && !std::isalpha('7') && std::toupper('q') == 'Q');
  KEXPECT(true);
}
}  // namespace ktest
