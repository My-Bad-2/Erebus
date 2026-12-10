#include <cstddef>

#include "string.h"

namespace KLIB_NAMESPACE {
char* strtok_r(char* __restrict str, const char* __restrict delim,
               char** __restrict saveptr) noexcept {
  if (str == nullptr) {
    str = *saveptr;
  }

  if (str == nullptr) [[unlikely]] {
    return nullptr;
  }

  str += strspn(str, delim);
  if (*str == '\0') {
    *saveptr = nullptr;
    return nullptr;
  }

  char* const token = str;
  str += strcspn(str, delim);
  if (*str != '\0') {
    *str = '\0';
    *saveptr = str + 1;
  } else {
    *saveptr = nullptr;
  }

  return token;
}

char* strtok(char* __restrict str, const char* __restrict delim) noexcept {
#ifdef KLIB_THREAD_LOCAL_STRTOK
  thread_local char* saved_ptr = nullptr;
#else
  static char* saved_ptr = nullptr;
#endif
  return strtok_r(str, delim, &saved_ptr);
}
}  // namespace KLIB_NAMESPACE