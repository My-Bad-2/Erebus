#pragma once

#define KTEST_CONCAT_INNER(a, b) a##b
#define KTEST_CONCAT(a, b) KTEST_CONCAT_INNER(a, b)

// The registration of one test: its body, and an entry in the ktest_cases section that the
// runner walks. The section is named like a C identifier so that lld never folds two entries.
#define KTEST_REGISTER(suite, name, mode, order, cpu)                                          \
  static void KTEST_CONCAT(ktest_body_, __LINE__)(std::uint32_t cpu) noexcept;                 \
  [[gnu::used, gnu::section("ktest_cases")]] static constinit const ::ktest::detail::TestCase  \
      KTEST_CONCAT(ktest_case_, __LINE__){#suite, #name, &KTEST_CONCAT(ktest_body_, __LINE__), \
                                          ::ktest::detail::Mode::mode,                         \
                                          ::ktest::detail::Order::order};                      \
  static void KTEST_CONCAT(ktest_body_, __LINE__)([[maybe_unused]] std::uint32_t cpu) noexcept

/// @brief Defines a test that runs on one CPU or thread while the others wait.
#define KTEST(suite, name) KTEST_REGISTER(suite, name, Bsp, Normal, ktest_cpu)

/// @brief Defines a test whose body runs on every participant at the same time. `cpu` names the
///        parameter that holds which one is running it; the BSP, or the first thread, is 0.
#define KTEST_ALL_CPUS(suite, name, cpu) KTEST_REGISTER(suite, name, AllCpus, Normal, cpu)

/// @brief A KTEST() that runs after every other test, for one that leaves the machine changed.
#define KTEST_LAST(suite, name) KTEST_REGISTER(suite, name, Bsp, Last, ktest_cpu)

/// @brief A KTEST() that runs after KTEST_LAST() tests, for tests that halt other CPUs.
#define KTEST_DESTRUCTIVE(suite, name) KTEST_REGISTER(suite, name, Bsp, Destructive, ktest_cpu)

#define KTEST_HERE std::source_location::current()

/// @brief Fails the test if `cond` is false.
#define KEXPECT(cond) ::ktest::detail::check(static_cast<bool>(cond), #cond, KTEST_HERE)

#define KEXPECT_EQ(a, b) ::ktest::detail::compare<::ktest::detail::Op::Eq>(a, b, #a, #b, KTEST_HERE)
#define KEXPECT_NE(a, b) ::ktest::detail::compare<::ktest::detail::Op::Ne>(a, b, #a, #b, KTEST_HERE)
#define KEXPECT_LT(a, b) ::ktest::detail::compare<::ktest::detail::Op::Lt>(a, b, #a, #b, KTEST_HERE)
#define KEXPECT_LE(a, b) ::ktest::detail::compare<::ktest::detail::Op::Le>(a, b, #a, #b, KTEST_HERE)
#define KEXPECT_GT(a, b) ::ktest::detail::compare<::ktest::detail::Op::Gt>(a, b, #a, #b, KTEST_HERE)
#define KEXPECT_GE(a, b) ::ktest::detail::compare<::ktest::detail::Op::Ge>(a, b, #a, #b, KTEST_HERE)

/// @brief Fails the test unless the two strings are equal. Null pointers count as "(null)".
#define KEXPECT_STREQ(a, b) ::ktest::detail::compare_strings(a, b, #a, #b, KTEST_HERE)

/// @brief Fails the test unless the two byte ranges are equal, and says where they first
///        differ.
#define KEXPECT_BYTES_EQ(a, b) ::ktest::detail::compare_bytes(a, b, #a, #b, KTEST_HERE)

// KREQUIRE_*: the same, then out of the test body.
#define KTEST_OR_RETURN(check) \
  do {                         \
    if (!(check)) {            \
      return;                  \
    }                          \
  } while (false)

// Tests the condition itself, so that the early return is plain to see for static analysis:
// `KREQUIRE(r.has_value());` makes the `*r` that follows provably safe.
#define KREQUIRE(cond)                                  \
  do {                                                  \
    if (!static_cast<bool>(cond)) {                     \
      ::ktest::detail::check(false, #cond, KTEST_HERE); \
      return;                                           \
    }                                                   \
  } while (false)
#define KREQUIRE_EQ(a, b) KTEST_OR_RETURN(KEXPECT_EQ(a, b))
#define KREQUIRE_NE(a, b) KTEST_OR_RETURN(KEXPECT_NE(a, b))
#define KREQUIRE_LT(a, b) KTEST_OR_RETURN(KEXPECT_LT(a, b))
#define KREQUIRE_LE(a, b) KTEST_OR_RETURN(KEXPECT_LE(a, b))
#define KREQUIRE_GT(a, b) KTEST_OR_RETURN(KEXPECT_GT(a, b))
#define KREQUIRE_GE(a, b) KTEST_OR_RETURN(KEXPECT_GE(a, b))
#define KREQUIRE_STREQ(a, b) KTEST_OR_RETURN(KEXPECT_STREQ(a, b))
#define KREQUIRE_BYTES_EQ(a, b) KTEST_OR_RETURN(KEXPECT_BYTES_EQ(a, b))

/// @brief Ends the test as skipped, saying why. Only in the test body itself.
#define KTEST_SKIP(reason)         \
  do {                             \
    ::ktest::detail::skip(reason); \
    return;                        \
  } while (false)
