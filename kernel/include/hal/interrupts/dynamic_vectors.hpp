#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace kernel::hw::interrupts {
class InterruptRegistration;

struct DynamicVectors {
  static constexpr std::uint8_t FIRST = 0x40;
  static constexpr std::uint8_t LAST = 0xBF;
  static constexpr std::size_t COUNT = LAST - FIRST + 1;

  std::array<std::atomic<std::uint64_t>, COUNT / 64> taken{};
  std::array<std::atomic<InterruptRegistration*>, COUNT> handlers{};
};

static_assert(DynamicVectors::COUNT % 64 == 0, "whole words of bits");
}  // namespace kernel::hw::interrupts
