#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <kformat/formatters.hpp>
#include <limits>
#include <optional>

#include "utils/maths.hpp"

namespace kernel::memory {
class PhysicalAddress {
 public:
  using ValueType = std::uintptr_t;
  using OffsetType = std::ptrdiff_t;

 private:
  ValueType m_address{0};

 public:
  constexpr PhysicalAddress() noexcept = default;
  constexpr explicit PhysicalAddress(ValueType address) noexcept : m_address{address} {}

  explicit PhysicalAddress(std::nullptr_t) =
      delete ("PhysicalAddress cannot be constructed from nullptr; use PhysicalAddress{}");

  template <typename T>
  explicit PhysicalAddress(T*) =
      delete ("PhysicalAddress cannot be constructed from a virtual pointer");

  [[nodiscard]] static constexpr PhysicalAddress from_pfn(std::uint64_t pfn,
                                                          unsigned page_shift = 12) noexcept {
    [[assume(page_shift < 64u)]];
    return PhysicalAddress{(pfn << page_shift)};
  }

  [[nodiscard]] constexpr ValueType value() const noexcept { return m_address; }
  [[nodiscard]] constexpr bool is_null() const noexcept { return m_address == 0; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_address != 0; }
  [[nodiscard]] constexpr explicit operator std::uint64_t() const noexcept { return m_address; }
  [[nodiscard]] constexpr std::uint64_t pfn(unsigned page_shift = 12) const noexcept {
    [[assume(page_shift < 64u)]];
    return (m_address >> page_shift);
  }

  [[nodiscard]] constexpr ValueType page_offset(std::size_t page_size = 0x1000) const noexcept {
    return m_address & (page_size - 1);
  }

  [[nodiscard]] constexpr bool in_range(PhysicalAddress base, std::size_t size) const noexcept {
    return m_address >= base.m_address && (m_address - base.m_address) < size;
  }

  [[nodiscard]] constexpr std::optional<PhysicalAddress> checked_add(
      std::size_t bytes) const noexcept {
    if (bytes > std::numeric_limits<ValueType>::max() - m_address) [[unlikely]] {
      return std::nullopt;
    }

    return PhysicalAddress{m_address + bytes};
  }

  [[nodiscard]] friend constexpr auto operator<=>(PhysicalAddress,
                                                  PhysicalAddress) noexcept = default;

  [[nodiscard]] friend constexpr PhysicalAddress operator+(PhysicalAddress addr,
                                                           OffsetType offset) noexcept {
    return PhysicalAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator+(OffsetType offset,
                                                           PhysicalAddress addr) noexcept {
    return PhysicalAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator-(PhysicalAddress addr,
                                                           OffsetType offset) noexcept {
    return PhysicalAddress{addr.m_address - static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr OffsetType operator-(PhysicalAddress lhs,
                                                      PhysicalAddress rhs) noexcept {
    return static_cast<OffsetType>(lhs.m_address - rhs.m_address);
  }

  constexpr PhysicalAddress& operator+=(OffsetType offset) noexcept {
    m_address += static_cast<ValueType>(offset);
    return *this;
  }

  constexpr PhysicalAddress& operator-=(OffsetType offset) noexcept {
    m_address -= static_cast<ValueType>(offset);
    return *this;
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator&(PhysicalAddress addr,
                                                           ValueType mask) noexcept {
    return PhysicalAddress{addr.m_address & mask};
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator|(PhysicalAddress addr,
                                                           ValueType mask) noexcept {
    return PhysicalAddress{addr.m_address | mask};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr PhysicalAddress align_up(ValueType alignment) const noexcept {
    return PhysicalAddress{utils::maths::align_up(m_address, alignment)};
  }

  [[nodiscard]] constexpr auto align_up_checked(ValueType alignment) const noexcept
      -> std::optional<PhysicalAddress> {
    if (const auto aligned = utils::maths::align_up_checked(m_address, alignment)) {
      return PhysicalAddress{*aligned};
    }

    return std::nullopt;
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr PhysicalAddress align_down(ValueType alignment) const noexcept {
    return PhysicalAddress{utils::maths::align_down(m_address, alignment)};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr bool is_aligned(ValueType alignment) const noexcept {
    return utils::maths::is_aligned(m_address, alignment);
  }
};

class VirtualAddress {
 public:
  using ValueType = std::uintptr_t;
  using OffsetType = std::ptrdiff_t;

 private:
  ValueType m_address{0};

 public:
  constexpr VirtualAddress() noexcept = default;
  constexpr explicit VirtualAddress(ValueType address) noexcept : m_address{address} {}

  template <typename T>
  explicit VirtualAddress(T* ptr) noexcept : m_address{reinterpret_cast<ValueType>(ptr)} {}
  constexpr explicit VirtualAddress(std::nullptr_t) noexcept : m_address{0} {}

  template <typename T>
  [[nodiscard]] T* as() const noexcept {
    return reinterpret_cast<T*>(m_address);
  }
  [[nodiscard]] constexpr ValueType value() const noexcept { return m_address; }

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_address != 0; }
  [[nodiscard]] constexpr bool is_null() const noexcept { return m_address == 0; }

  [[nodiscard]] constexpr bool is_upper_half() const noexcept { return (m_address >> 63) != 0; }
  [[nodiscard]] constexpr bool is_lower_half() const noexcept { return (m_address >> 63) == 0; }

  [[nodiscard]] constexpr VirtualAddress canonicalize(unsigned va_bits = 48) const noexcept {
    [[assume(va_bits >= 32u && va_bits <= 64u)]];
    if (va_bits == 64) {
      return *this;
    }

    unsigned shift = 64u - va_bits;
    const auto signed_addr = static_cast<std::int64_t>(m_address << shift) >> shift;
    return VirtualAddress{static_cast<ValueType>(signed_addr)};
  }

  [[nodiscard]] constexpr bool is_canonical(unsigned va_bits = 48) const noexcept {
    return canonicalize(va_bits).m_address == m_address;
  }

  [[nodiscard]] constexpr ValueType page_offset(const std::size_t align = 0x1000) const noexcept {
    return m_address & (align - 1);
  }

  // Generic page-table index for level in [1, 5] (PML1..PML5).
  [[nodiscard]] constexpr ValueType pt_index(unsigned level) const noexcept {
    [[assume(level >= 1 && level <= 5)]];
    return (m_address >> (12u + (level - 1u) * 9u)) & 0x1FFu;
  }

  [[nodiscard]] constexpr ValueType pml1_index() const noexcept { return pt_index(1); }
  [[nodiscard]] constexpr ValueType pml2_index() const noexcept { return pt_index(2); }
  [[nodiscard]] constexpr ValueType pml3_index() const noexcept { return pt_index(3); }
  [[nodiscard]] constexpr ValueType pml4_index() const noexcept { return pt_index(4); }
  [[nodiscard]] constexpr ValueType pml5_index() const noexcept { return pt_index(5); }

  [[nodiscard]] constexpr bool in_range(VirtualAddress base, std::size_t size) const noexcept {
    return m_address >= base.m_address && (m_address - base.m_address) < size;
  }

  [[nodiscard]] constexpr auto checked_add(std::size_t bytes) const noexcept
      -> std::optional<VirtualAddress> {
    if (bytes > std::numeric_limits<ValueType>::max() - m_address) [[unlikely]] {
      return std::nullopt;
    }

    return VirtualAddress{m_address + bytes};
  }

  [[nodiscard]] friend constexpr auto operator<=>(VirtualAddress,
                                                  VirtualAddress) noexcept = default;

  [[nodiscard]] friend constexpr VirtualAddress operator+(VirtualAddress addr,
                                                          const OffsetType offset) noexcept {
    return VirtualAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr VirtualAddress operator+(const OffsetType offset,
                                                          VirtualAddress addr) noexcept {
    return VirtualAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr VirtualAddress operator-(VirtualAddress addr,
                                                          const OffsetType offset) noexcept {
    return VirtualAddress{addr.m_address - static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr OffsetType operator-(VirtualAddress lhs,
                                                      VirtualAddress rhs) noexcept {
    return static_cast<OffsetType>(lhs.m_address - rhs.m_address);
  }

  [[nodiscard]] friend constexpr VirtualAddress operator&(VirtualAddress addr,
                                                          ValueType mask) noexcept {
    return VirtualAddress{addr.m_address & mask};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr VirtualAddress align_down(ValueType alignment) const noexcept {
    return VirtualAddress{utils::maths::align_down(m_address, alignment)};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr VirtualAddress align_up(ValueType alignment) const noexcept {
    return VirtualAddress{utils::maths::align_up(m_address, alignment)};
  }

  [[nodiscard]] constexpr std::optional<VirtualAddress> align_up_checked(
      ValueType alignment) const noexcept {
    if (const auto aligned = utils::maths::align_up_checked(m_address, alignment)) {
      return VirtualAddress{*aligned};
    }

    return std::nullopt;
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr bool is_aligned(ValueType alignment) const noexcept {
    return utils::maths::is_aligned(m_address, alignment);
  }

  constexpr VirtualAddress& operator+=(const OffsetType size) noexcept {
    m_address += static_cast<ValueType>(size);
    return *this;
  }

  constexpr VirtualAddress& operator-=(const OffsetType size) noexcept {
    m_address -= static_cast<ValueType>(size);
    return *this;
  }
};

class DirectMap {
  inline static std::uintptr_t s_hhdm_base{0};
  inline static std::size_t s_hhdm_size{0};

 public:
  static void initialize(const std::uintptr_t base, const std::size_t size = 0) noexcept {
    s_hhdm_base = base;
    s_hhdm_size = size;
  }

  [[nodiscard]] static bool is_initialized() noexcept { return s_hhdm_base != 0; }
  [[nodiscard]] static std::uintptr_t base() noexcept { return s_hhdm_base; }
  [[nodiscard]] static std::size_t size() noexcept { return s_hhdm_size; }

  [[nodiscard]] static bool contains(const VirtualAddress addr) noexcept {
    if (s_hhdm_base == 0 || addr.value() < s_hhdm_base) {
      return false;
    }

    return s_hhdm_size == 0 || (addr.value() - s_hhdm_base) < s_hhdm_size;
  }

  [[nodiscard]] static VirtualAddress phys_to_virt(const PhysicalAddress addr) noexcept {
    return VirtualAddress{addr.value() + s_hhdm_base};
  }

  template <typename T>
  [[nodiscard]] static T* as(const PhysicalAddress addr) noexcept {
    return phys_to_virt(addr).as<T>();
  }

  [[nodiscard]] static std::optional<PhysicalAddress> virt_to_phys(
      const VirtualAddress addr) noexcept {
    if (!contains(addr)) [[unlikely]] {
      return std::nullopt;
    }

    return PhysicalAddress{addr.value() - s_hhdm_base};
  }
};
}  // namespace kernel::memory

namespace klib {
template <>
struct formatter<kernel::memory::PhysicalAddress> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const kernel::memory::PhysicalAddress& address,
                               const FormatSpec& spec) noexcept {
    FormatSpec hex_spec = spec;
    hex_spec.base = 16;
    hex_spec.alt_form = true;
    formatter<std::uintptr_t>::format(buf, address.value(), hex_spec);
  }
};

template <>
struct formatter<kernel::memory::VirtualAddress> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const kernel::memory::VirtualAddress& address,
                               const FormatSpec& spec) noexcept {
    FormatSpec hex_spec = spec;
    hex_spec.base = 16;
    hex_spec.alt_form = true;
    formatter<std::uintptr_t>::format(buf, address.value(), hex_spec);
  }
};
}  // namespace klib
