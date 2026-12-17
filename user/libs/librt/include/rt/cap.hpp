#pragma once

#include <utility>

#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::rt {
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

class UniqueCap {
  sys::CapId m_cap{sys::NULL_CAP};
  bool m_owned{true};

 public:
  constexpr UniqueCap() noexcept = default;
  constexpr explicit UniqueCap(sys::CapId cap, bool owned = true) noexcept
      : m_cap(cap), m_owned(owned) {}

  UniqueCap(const UniqueCap&) = delete;
  UniqueCap& operator=(const UniqueCap&) = delete;

  UniqueCap(UniqueCap&& other) noexcept
      : m_cap(std::exchange(other.m_cap, sys::NULL_CAP)),
        m_owned(std::exchange(other.m_owned, true)) {}

  UniqueCap& operator=(UniqueCap&& other) noexcept {
    if (this != &other) {
      reset();
      m_cap = std::exchange(other.m_cap, sys::NULL_CAP);
      m_owned = std::exchange(other.m_owned, true);
    }

    return *this;
  }

  ~UniqueCap() noexcept { reset(); }

  [[nodiscard]] constexpr sys::CapId get() const noexcept { return m_cap; }
  [[nodiscard]] constexpr bool valid() const noexcept { return !m_cap.is_null(); }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return valid(); }

  [[nodiscard]] sys::CapId release() noexcept {
    m_owned = true;
    return std::exchange(m_cap, sys::NULL_CAP);
  }

  void reset(sys::CapId next = sys::NULL_CAP, bool owned = true) noexcept {
    if (m_owned && !m_cap.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_cap);
    }

    m_cap = next;
    m_owned = owned;
  }

  void revoke_and_reset(sys::CapId next = sys::NULL_CAP, bool owned = true) noexcept {
    if (m_owned && !m_cap.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, m_cap);
      (void)sys::cap::remove(sys::NULL_CAP, m_cap);
    }

    m_cap = next;
    m_owned = owned;
  }
};

class MappedRegion {
  void* m_ptr{nullptr};

 public:
  constexpr MappedRegion() noexcept = default;
  constexpr explicit MappedRegion(void* ptr) noexcept : m_ptr(ptr) {}

  MappedRegion(const MappedRegion&) = delete;
  MappedRegion& operator=(const MappedRegion&) = delete;

  MappedRegion(MappedRegion&& other) noexcept : m_ptr(std::exchange(other.m_ptr, nullptr)) {}

  MappedRegion& operator=(MappedRegion&& other) noexcept {
    if (this != &other) {
      reset();
      m_ptr = std::exchange(other.m_ptr, nullptr);
    }

    return *this;
  }

  ~MappedRegion() noexcept { reset(); }

  [[nodiscard]] constexpr void* ptr() const noexcept { return m_ptr; }
  [[nodiscard]] constexpr bool valid() const noexcept { return m_ptr != nullptr; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return valid(); }

  [[nodiscard]] void* release() noexcept { return std::exchange(m_ptr, nullptr); }

  void reset(void* next = nullptr) noexcept {
    if (m_ptr != nullptr) {
      (void)sys::mem::unmap(m_ptr);
    }

    m_ptr = next;
  }
};
}  // namespace user::rt
