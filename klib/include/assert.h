#include "internal/compiler.h"

#ifdef __cplusplus
extern "C" {
#endif

[[noreturn]] void __assert_fail(const char* assertion, const char* file, unsigned int line,
                                const char* function) KLIB_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#undef assert

#ifdef NDEBUG
#define assert(...) ((void)0)
#else
#define assert(...) \
  ((__VA_ARGS__) ? (void)0 : __assert_fail(#__VA_ARGS__, __FILE__, __LINE__, __func__))
#endif
