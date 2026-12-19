#pragma once

#include <concepts>
#include <containers/vector.hpp>
#include <math/maths.hpp>

#include "pci/regs.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"

namespace user::pci {
template <typename T>
concept ConfigWord = std::same_as<T, std::uint8_t> || std::same_as<T, std::uint16_t> ||
                     std::same_as<T, std::uint32_t>;

class EcamSpace {
 public:
  struct MappedWindow {
    std::uint16_t segment{0};
    std::uint8_t start_bus{0};
    std::uint8_t end_bus{0};
    std::uint64_t offset{0};  // Byte offset inside the segment's [start_bus...end_bus] window.
    std::uint64_t bytes{0};

    std::byte* base{nullptr};
  };

 private:
  ulib::Vector<MappedWindow> m_windows{};
  // Serializes read-modify-write config sequences across concurrent worker threads.
  mutable rt::SpinLock m_rmw_lock{};

  void unmap_all() noexcept;

 public:
  EcamSpace() noexcept = default;
  EcamSpace(const EcamSpace&) = delete;
  EcamSpace& operator=(const EcamSpace&) = delete;
  EcamSpace(EcamSpace&& other) noexcept;
  EcamSpace& operator=(EcamSpace&& other) noexcept;
  ~EcamSpace() noexcept;

  [[nodiscard]] static sys::Result<EcamSpace> map_all(
      std::span<const sys::BootInfo::PciConfig> configs) noexcept;

  [[nodiscard]] std::span<const MappedWindow> windows() const noexcept { return m_windows.view(); }

  // Returns the 4 KiB ECAM base pointer for `bdf`, or nullptr if unmapped / kernel-reserved.
  [[nodiscard]] volatile std::byte* function_base(Bdf bdf) const noexcept;

  [[nodiscard]] bool has_function(Bdf bdf) const noexcept { return function_base(bdf) != nullptr; }

  template <ConfigWord T>
  [[nodiscard]] sys::Result<T> read(Bdf bdf, std::uint16_t reg_offset) const noexcept {
    if (!ulib::maths::is_aligned(reg_offset, sizeof(T)) ||
        reg_offset > CONFIG_SPACE_BYTES - sizeof(T)) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    volatile std::byte* base = function_base(bdf);
    if (base == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    return *reinterpret_cast<const volatile T*>(base + reg_offset);
  }

  template <ConfigWord T>
  [[nodiscard]] sys::Result<void> write(Bdf bdf, std::uint16_t reg_offset, T value) const noexcept {
    if (!ulib::maths::is_aligned(reg_offset, sizeof(T)) ||
        reg_offset > CONFIG_SPACE_BYTES - sizeof(T)) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    volatile std::byte* base = function_base(bdf);
    if (base == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    *reinterpret_cast<volatile T*>(base + reg_offset) = value;
    return {};
  }

  template <ConfigWord T, typename Fn>
  [[nodiscard]] sys::Result<void> modify(Bdf bdf, std::uint16_t reg_offset,
                                         Fn&& fn) const noexcept {
    rt::LockGuard guard{m_rmw_lock};
    auto cur = read<T>(bdf, reg_offset);
    if (!cur) [[unlikely]] {
      return std::unexpected(cur.error());
    }

    return write<T>(bdf, reg_offset, static_cast<T>(fn(*cur)));
  }
};
}  // namespace user::pci