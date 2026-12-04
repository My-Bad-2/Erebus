#pragma once

#include <cstdint>
#include <expected>

#include "core/errors.hpp"

namespace kernel::hw::ipi {
using Function = void (*)(void* arg);
using Selector = bool (*)(std::uint32_t cpu, const void* ctx);
enum class Wait : bool {
  No = false,
  Yes = true,
};

std::expected<void, Error> call(std::uint32_t cpu, Function fn, void* arg,
                                Wait wait = Wait::Yes) noexcept;
std::uint32_t call_many(Selector select, const void* ctx, Function fn, void* arg,
                        Wait wait = Wait::Yes) noexcept;
void call_all(Function fn, void* arg, Wait wait = Wait::Yes) noexcept;
void send_reschedule(std::uint32_t cpu) noexcept;
void poll() noexcept;
void initialize() noexcept;

inline std::uint32_t call_others(const Function fn, void* arg,
                                 const Wait wait = Wait::Yes) noexcept {
  return call_many(nullptr, nullptr, fn, arg, wait);
}
}  // namespace kernel::hw::ipi
