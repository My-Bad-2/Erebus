#pragma once

#include <stddef.h>

#include "internal/compiler.h"

KLIB_BEGIN_DECLS

void* memset(void* dest, int ch, size_t count) KLIB_NOEXCEPT;
void* memcpy(void* __restrict dest, const void* __restrict src, size_t count) KLIB_NOEXCEPT;
void* memmove(void* dest, const void* src, size_t count) KLIB_NOEXCEPT;
[[gnu::pure]] int memcmp(const void* s1, const void* s2, size_t count) KLIB_NOEXCEPT;
[[gnu::pure]] void* memchr(const void* ptr, int ch, size_t count) KLIB_NOEXCEPT;

[[gnu::nonnull(1), gnu::pure]] size_t strlen(const char* str) KLIB_NOEXCEPT;
[[gnu::nonnull(1), gnu::pure]] size_t strnlen(const char* str, size_t maxlen) KLIB_NOEXCEPT;

[[gnu::nonnull(1, 2), gnu::pure]] int strncmp(const char* s1, const char* s2,
                                              size_t count) KLIB_NOEXCEPT;
[[gnu::nonnull(1, 2), gnu::pure]] int strcmp(const char* s1, const char* s2) KLIB_NOEXCEPT;

[[gnu::nonnull(1, 2), gnu::returns_nonnull]] char* strcpy(char* __restrict dest,
                                                          const char* __restrict src) KLIB_NOEXCEPT;
[[gnu::nonnull(1, 2), gnu::returns_nonnull]] char* strncpy(char* __restrict dest,
                                                           const char* __restrict src,
                                                           size_t count) KLIB_NOEXCEPT;

[[gnu::nonnull(1, 2), gnu::returns_nonnull]] char* strcat(char* __restrict dest,
                                                          const char* __restrict src) KLIB_NOEXCEPT;
[[gnu::nonnull(1, 2), gnu::returns_nonnull]] char* strncat(char* __restrict dest,
                                                           const char* __restrict src,
                                                           size_t count) KLIB_NOEXCEPT;

[[gnu::nonnull(1), gnu::pure]] char* strchr(const char* str, int ch) KLIB_NOEXCEPT;
[[gnu::nonnull(1), gnu::pure]] char* strrchr(const char* str, int ch) KLIB_NOEXCEPT;

[[gnu::nonnull(1, 2), gnu::pure]] size_t strspn(const char* str, const char* accept) KLIB_NOEXCEPT;
[[gnu::nonnull(1, 2), gnu::pure]] size_t strcspn(const char* str, const char* reject) KLIB_NOEXCEPT;
[[gnu::nonnull(1, 2), gnu::pure]] char* strpbrk(const char* str, const char* accept) KLIB_NOEXCEPT;
[[gnu::nonnull(1, 2), gnu::pure]] char* strstr(const char* haystack,
                                               const char* needle) KLIB_NOEXCEPT;

[[gnu::nonnull(2, 3)]] char* strtok_r(char* __restrict str, const char* __restrict delim,
                                      char** __restrict saveptr) KLIB_NOEXCEPT;
[[gnu::nonnull(2)]] char* strtok(char* __restrict str, const char* __restrict delim) KLIB_NOEXCEPT;

KLIB_END_DECLS
