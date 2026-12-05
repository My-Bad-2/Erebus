#include "../include/string.hpp"
#include "string.h"

namespace KLIB_NAMESPACE {
// Reads aligned 8-byte words only so a match never causes a read into an unmapped page past it.
void* memchr(const void* ptr, int ch, std::size_t count) noexcept {
  using string::has_zero_byte;
  using string::unaligned_load;

  if (count == 0) [[unlikely]] {
    return nullptr;
  }

  const std::uint64_t pattern = string::broadcast_byte(static_cast<std::uint8_t>(ch));
  const std::uint32_t offset = string::word_offset(ptr);
  auto word = reinterpret_cast<std::uintptr_t>(ptr) & ~std::uintptr_t{7};

  // Mask out bytes before `ptr` in its first word so they cannot fake a match or borrow.
  const std::uint64_t garbage = string::low_bytes(offset);
  const std::uint64_t first = string::load_aligned_word(ptr);
  if (const std::uint64_t match = has_zero_byte((first ^ pattern) | garbage)) {
    const std::size_t pos = (static_cast<std::size_t>(std::countr_zero(match)) / 8) - offset;
    return pos < count ? reinterpret_cast<void*>(word + offset + pos) : nullptr;
  }

  const std::size_t head = 8 - offset;
  if (count <= head) {
    return nullptr;
  }

  std::size_t remaining = count - head;
  word += 8;

  for (; remaining >= 32; word += 32, remaining -= 32) {
    for (std::size_t i = 0; i < 4; ++i) {
      const auto w = unaligned_load<std::uint64_t>(reinterpret_cast<const void*>(word + i * 8));
      if (const std::uint64_t match = has_zero_byte(w ^ pattern)) [[unlikely]] {
        return reinterpret_cast<void*>(word + i * 8 +
                                       (static_cast<std::size_t>(std::countr_zero(match)) / 8));
      }
    }
  }

  while (remaining > 0) {
    const auto w = unaligned_load<std::uint64_t>(reinterpret_cast<const void*>(word));
    if (const std::uint64_t match = has_zero_byte(w ^ pattern)) [[unlikely]] {
      const std::size_t idx = static_cast<std::size_t>(std::countr_zero(match)) / 8;
      return idx < remaining ? reinterpret_cast<void*>(word + idx) : nullptr;
    }

    if (remaining <= 8) {
      break;
    }

    word += 8;
    remaining -= 8;
  }

  return nullptr;
}
}  // namespace KLIB_NAMESPACE
