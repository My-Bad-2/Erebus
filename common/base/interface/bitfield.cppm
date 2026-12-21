module;

#include <macros/compiler.h>

export module erebus.base:bitfield;

import std;

export namespace KLIB_NAMESPACE::bitfield {
template <std::size_t Width, std::unsigned_integral T>
consteval T make_mask() {
  if constexpr (Width >= sizeof(T) * 8) {
    return std::numeric_limits<T>::max();
  } else {
    return static_cast<T>((T{1} << Width) - 1);
  }
}

enum class Access { RW, RO, WO };

template <typename T>
concept ReadableReg = (T::access == Access::RW || T::access == Access::RO);

template <typename T>
concept WritableReg = (T::access == Access::RW || T::access == Access::WO);
}  // namespace KLIB_NAMESPACE::bitfield
