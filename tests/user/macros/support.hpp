#pragma once

/// @brief Fails the test unless `result` holds a value, and says which error it holds if not.
#define KEXPECT_OK(result) ::user::testing::expect_ok((result), #result, KTEST_HERE)

/// @brief KEXPECT_OK(), then out of the test body. The check is spelled out here, so that
///        static analysis sees `*result` is safe after it.
#define KREQUIRE_OK(result)                                      \
  do {                                                           \
    if (!(result).has_value()) {                                 \
      ::user::testing::expect_ok((result), #result, KTEST_HERE); \
      return;                                                    \
    }                                                            \
  } while (false)

/// @brief Fails the test unless `result` failed, with `error`.
#define KEXPECT_ERROR(result, error) \
  ::user::testing::expect_error((result), (error), #result, KTEST_HERE)
