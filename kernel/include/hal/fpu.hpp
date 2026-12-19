#pragma once

#include <array>
#include <bit/bitfield.hpp>
#include <cstddef>
#include <cstdint>

#include "patch/static_call.hpp"

namespace kernel::hw::fpu {
inline constexpr std::uint32_t MSR_IA32_XFD = 0x1C4;
inline constexpr std::uint32_t MSR_IA32_XFD_ERR = 0x1C5;
inline constexpr std::uint32_t MSR_IA32_XSS = 0xDA0;

inline constexpr std::uint16_t DEFAULT_FCW = 0x037F;
inline constexpr std::uint32_t DEFAULT_MXCSR = 0x1F80;

inline constexpr std::size_t AREA_ALIGNMENT = 64;

class Ia32Xfd {
  std::uint64_t m_data{0};

 public:
  constexpr explicit Ia32Xfd(std::uint64_t raw = 0) noexcept : m_data(raw) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(xtiledata, 18)
};

inline constexpr Ia32Xfd XFD_NO_AMX = Ia32Xfd{}.with_xtiledata();

class Ia32XfdErr {
  std::uint64_t m_data{0};

 public:
  constexpr explicit Ia32XfdErr(std::uint64_t raw = 0) noexcept : m_data(raw) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(xtiledata, 18)
};

class Ia32Xss {
  std::uint64_t m_data{0};

 public:
  constexpr explicit Ia32Xss(std::uint64_t raw = 0) noexcept : m_data(raw) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(pt, 8)
  BF_BIT_RW(pasid, 10)
  BF_BIT_RW(cet_u, 11)
  BF_BIT_RW(cet_s, 12)
  BF_BIT_RW(hdc, 13)
  BF_BIT_RW(uintr, 14)
  BF_BIT_RW(lbr, 15)
  BF_BIT_RW(hwp, 16)
};

struct LegacyArea {
  std::uint16_t fcw{DEFAULT_FCW};
  std::array<std::uint8_t, 22> unused{};
  std::uint32_t mxcsr{DEFAULT_MXCSR};
};
static_assert(offsetof(LegacyArea, mxcsr) == 24);
static_assert(sizeof(LegacyArea) == 28);
static_assert(std::is_trivially_copyable_v<LegacyArea>);

struct alignas(64) XSaveHeader {
  std::uint64_t xstate_bv{0};  // Bitmask of state components currently holding non-initial state
  std::uint64_t xcomp_bv{0};   // Bit 63 = Compacted format; bits [62:0] = components in layout
  std::array<std::uint64_t, 6> reserved{};
};
static_assert(sizeof(XSaveHeader) == 64, "XSaveHeader must be exactly 64 bytes");

inline constexpr std::size_t XSAVE_HEADER_OFFSET = 512;

void initialize() noexcept;

[[nodiscard]] std::uint64_t state_mask(bool amx = false) noexcept;
[[nodiscard]] std::size_t area_size(bool amx = false) noexcept;
[[nodiscard]] bool amx_available() noexcept;

// Requires: area is 64-byte aligned, and area_size() bytes of it are zero.
void init_area(void* area, std::uint64_t mask) noexcept;
void set_area_mask(void* area, std::uint64_t mask) noexcept;

DECLARE_STATIC_CALL(void, save, void* buffer, std::uint64_t mask);
DECLARE_STATIC_CALL(void, restore, const void* buffer, std::uint64_t mask);
DECLARE_STATIC_CALL(void, saves, void* buffer, std::uint64_t mask);
DECLARE_STATIC_CALL(void, restores, const void* buffer, std::uint64_t mask);
}  // namespace kernel::hw::fpu