#pragma once

#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
inline void close_cap(sys::CapId& cap) noexcept {
  if (!cap.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, cap);
    cap = sys::NULL_CAP;
  }
}

inline void revoke_and_close(sys::CapId& cap) noexcept {
  if (!cap.is_null()) {
    (void)sys::cap::revoke(sys::NULL_CAP, cap);
    (void)sys::cap::remove(sys::NULL_CAP, cap);
    cap = sys::NULL_CAP;
  }
}
}  // namespace user::root
