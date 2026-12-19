#include <cctype>
#include <concepts>
#include <cstdlib>
#include <type_traits>

namespace {
template <std::signed_integral T>
[[nodiscard, gnu::always_inline]] constexpr T atoX(const char* str) noexcept {
  while (isspace(static_cast<unsigned char>(*str))) {
    ++str;
  }

  bool neg = false;
  if (*str == '-') {
    neg = true;
    ++str;
  } else if (*str == '+') {
    ++str;
  }

  using U = std::make_unsigned_t<T>;
  U res = 0;

  while (true) {
    const auto d = static_cast<unsigned>(static_cast<unsigned char>(*str)) - '0';
    if (d >= 10) {
      break;
    }

    res = res * 10 + d;
    ++str;
  }

  return static_cast<T>(neg ? U{0} - res : res);
}
}  // namespace

extern "C" {
int atoi(const char* str) noexcept { return atoX<int>(str); }
long atol(const char* str) noexcept { return atoX<long>(str); }
long long atoll(const char* str) noexcept { return atoX<long long>(str); }
}  // extern "C"
