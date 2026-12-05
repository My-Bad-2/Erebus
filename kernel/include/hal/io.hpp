#pragma once

#include <cstddef>
#include <cstdint>
#include <maths.hpp>

#include "memory/address.hpp"
#include "utils/assert.hpp"

namespace kernel::hw {
enum class IoType : std::uint8_t {
  PMIO,  // Port-Mapped I/O
  MMIO   // Memory-Mapped I/O
};

template <typename T>
concept PmioWidth =
    klib::maths::UnsignedInt<T> && (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4);

template <typename T>
concept MmioWidth = klib::maths::UnsignedInt<T> &&
                    (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);

namespace pmio {
template <PmioWidth T>
[[nodiscard, gnu::always_inline]] T read(const std::uint16_t port) noexcept {
  T ret;
  if constexpr (sizeof(T) == 1) {
    asm volatile("inb %w1, %0" : "=a"(ret) : "Nd"(port) : "memory");
  } else if constexpr (sizeof(T) == 2) {
    asm volatile("inw %w1, %0" : "=a"(ret) : "Nd"(port) : "memory");
  } else {
    asm volatile("inl %w1, %0" : "=a"(ret) : "Nd"(port) : "memory");
  }

  return ret;
}

template <PmioWidth T>
[[gnu::always_inline]] void write(const std::uint16_t port, const T val) noexcept {
  if constexpr (sizeof(T) == 1) {
    asm volatile("outb %0, %w1" : : "a"(val), "Nd"(port) : "memory");
  } else if constexpr (sizeof(T) == 2) {
    asm volatile("outw %0, %w1" : : "a"(val), "Nd"(port) : "memory");
  } else {
    asm volatile("outl %0, %w1" : : "a"(val), "Nd"(port) : "memory");
  }
}

[[gnu::always_inline]] inline void io_wait() noexcept {
  asm volatile("outb %%al, $0x80" : : "a"(std::uint8_t{0}) : "memory");
}
}  // namespace pmio

namespace mmio {
template <MmioWidth T>
[[nodiscard, gnu::always_inline]] T read(const std::uintptr_t addr) noexcept {
  T val;
  asm volatile("mov %1, %0"
               : "=r"(val)
               : "m"(*reinterpret_cast<const volatile T*>(addr))
               : "memory");
  return val;
}

template <MmioWidth T>
[[gnu::always_inline]] void write(const std::uintptr_t addr, const T val) noexcept {
  asm volatile("mov %1, %0" : "=m"(*reinterpret_cast<volatile T*>(addr)) : "r"(val) : "memory");
}

[[gnu::always_inline]] inline void read_barrier() noexcept { asm volatile("lfence" ::: "memory"); }
[[gnu::always_inline]] inline void write_barrier() noexcept { asm volatile("sfence" ::: "memory"); }
[[gnu::always_inline]] inline void full_barrier() noexcept { asm volatile("mfence" ::: "memory"); }
}  // namespace mmio

class PmioResource {
  std::uint16_t m_base{0};
  std::uint8_t m_stride{1};

 public:
  constexpr PmioResource() noexcept = default;
  constexpr explicit PmioResource(const std::uint16_t base, const std::uint8_t stride = 1) noexcept
      : m_base{base}, m_stride{stride} {}

  constexpr void set_base(const std::uint16_t base) noexcept { m_base = base; }
  [[nodiscard]] constexpr std::uint16_t base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::uint8_t stride() const noexcept { return m_stride; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_base != 0; }

  [[nodiscard]] constexpr PmioResource subresource(const std::size_t offset) const noexcept {
    return PmioResource{static_cast<std::uint16_t>(m_base + offset * m_stride), m_stride};
  }

  template <PmioWidth T>
  [[gnu::always_inline]] void write(const std::size_t offset, const T val) const noexcept {
    pmio::write<T>(static_cast<std::uint16_t>(m_base + offset * m_stride), val);
  }

  template <PmioWidth T>
  [[nodiscard, gnu::always_inline]] T read(const std::size_t offset) const noexcept {
    return pmio::read<T>(static_cast<std::uint16_t>(m_base + offset * m_stride));
  }
};

class MmioResource {
  memory::VirtualAddress m_base{};
  std::uint8_t m_stride{1};

 public:
  constexpr MmioResource() noexcept = default;
  constexpr explicit MmioResource(const memory::VirtualAddress base,
                                  const std::uint8_t stride = 1) noexcept
      : m_base{base}, m_stride{stride} {}

  constexpr void set_base(const memory::VirtualAddress addr) noexcept { m_base = addr; }
  [[nodiscard]] constexpr memory::VirtualAddress base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::uint8_t stride() const noexcept { return m_stride; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return !m_base.is_null(); }

  [[nodiscard]] constexpr MmioResource subresource(const std::size_t offset) const noexcept {
    return MmioResource{memory::VirtualAddress{m_base.value() + offset * m_stride}, m_stride};
  }

  template <MmioWidth T>
  [[gnu::always_inline]] void write(const std::size_t offset, const T val) const noexcept {
    mmio::write<T>(m_base.value() + offset * m_stride, val);
  }

  template <MmioWidth T>
  [[nodiscard, gnu::always_inline]] T read(const std::size_t offset) const noexcept {
    return mmio::read<T>(m_base.value() + offset * m_stride);
  }
};

class IoResource {
  std::uintptr_t m_base{0};
  IoType m_type{IoType::PMIO};
  std::uint8_t m_stride{1};

 public:
  constexpr IoResource() noexcept = default;

  constexpr explicit IoResource(const IoType type, const std::uintptr_t base,
                                const std::uint8_t stride = 1) noexcept
      : m_base{base}, m_type{type}, m_stride{stride} {}

  constexpr explicit IoResource(const PmioResource pmio_res) noexcept
      : m_base{pmio_res.base()}, m_type{IoType::PMIO}, m_stride{pmio_res.stride()} {}

  constexpr explicit IoResource(const MmioResource mmio_res) noexcept
      : m_base{mmio_res.base().value()}, m_type{IoType::MMIO}, m_stride{mmio_res.stride()} {}

  [[nodiscard]] constexpr IoType type() const noexcept { return m_type; }
  [[nodiscard]] constexpr std::uintptr_t base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::uint8_t stride() const noexcept { return m_stride; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_base != 0; }

  [[nodiscard]] constexpr PmioResource as_pmio() const noexcept {
    KASSERT(m_type == IoType::PMIO);
    return PmioResource{static_cast<std::uint16_t>(m_base), m_stride};
  }

  [[nodiscard]] constexpr MmioResource as_mmio() const noexcept {
    KASSERT(m_type == IoType::MMIO);
    return MmioResource{memory::VirtualAddress{m_base}, m_stride};
  }

  template <MmioWidth T>
  [[gnu::always_inline]] void write(const std::size_t offset, const T val) const noexcept {
    if constexpr (PmioWidth<T>) {
      if (m_type == IoType::PMIO) {
        as_pmio().write<T>(offset, val);
        return;
      }
    } else {
      KASSERT(m_type == IoType::MMIO);
    }

    as_mmio().write<T>(offset, val);
  }

  template <MmioWidth T>
  [[nodiscard, gnu::always_inline]] T read(const std::size_t offset) const noexcept {
    if constexpr (PmioWidth<T>) {
      if (m_type == IoType::PMIO) {
        return as_pmio().read<T>(offset);
      }
    } else {
      KASSERT(m_type == IoType::MMIO);
    }

    return as_mmio().read<T>(offset);
  }
};
}  // namespace kernel::hw
