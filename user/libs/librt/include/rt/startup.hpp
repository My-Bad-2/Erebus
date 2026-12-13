#pragma once

#include <maths.hpp>
#include <optional>
#include <span>
#include <string_view>

#include "rt/runtime.hpp"
#include "sys/abi.hpp"

namespace user::rt {
[[nodiscard]] constexpr bool validate_framebuffer(const sys::BootInfo::Framebuffer& fb) noexcept {
  if (!fb.valid() || fb.width == 0 || fb.height == 0 ||
      (fb.bpp != 16 && fb.bpp != 24 && fb.bpp != 32) || fb.page_offset >= 4096u ||
      (fb.mapped_bytes % 4096u) != 0 || fb.rotation > 3) {
    return false;
  }

  const auto min_pitch = ulib::maths::checked_mul<std::uint64_t>(fb.width, fb.bpp / 8u);
  const auto raw_bytes = ulib::maths::checked_mul<std::uint64_t>(fb.pitch, fb.height);
  const auto needed = raw_bytes
                          ? ulib::maths::checked_add<std::uint64_t>(fb.page_offset, *raw_bytes)
                          : std::nullopt;
  if (!min_pitch || fb.pitch < *min_pitch || !needed || *needed > fb.mapped_bytes) {
    return false;
  }

  const auto valid_mask = [bpp = fb.bpp](std::uint8_t shift, std::uint8_t size) constexpr noexcept {
    return static_cast<std::uint32_t>(shift) + size <= bpp;
  };
  return valid_mask(fb.red_mask_shift, fb.red_mask_size) &&
         valid_mask(fb.green_mask_shift, fb.green_mask_size) &&
         valid_mask(fb.blue_mask_shift, fb.blue_mask_size);
}

struct StartupInfo {
  static constexpr std::uint64_t MAGIC = 0x4F464E4954525453ul;  // "STRTINFO"
  static constexpr std::uint32_t VERSION = 3;

  struct NamedCap {
    static constexpr std::size_t MAX_NAME = 24;
    char name[MAX_NAME];
    sys::CapId cap;
    std::uint32_t flags;

    [[nodiscard]] std::string_view name_view() const noexcept {
      std::size_t len = 0;
      while (len < MAX_NAME && name[len] != '\0') {
        ++len;
      }

      return {name, len};
    }
  };
  static_assert(sizeof(NamedCap) == 32);

  std::uint64_t magic;
  std::uint32_t version;
  std::uint32_t size;
  sys::CapId registry;  // Service registry Endpoint CapId in child's CSpace, or NULL_CAP.
  std::uint32_t cap_count;
  std::uint32_t cap_offset;
  std::uint32_t pci_config_count;
  std::uint32_t pci_config_offset;
  std::uint32_t reserved;
  std::uint64_t rsdp_phys;  // Physical address of ACPI RSDP (non-zero only for acpi_service).
  sys::BootInfo::Framebuffer framebuffer;

  [[nodiscard]] constexpr bool has_framebuffer() const noexcept { return framebuffer.valid(); }
  [[nodiscard]] std::span<const NamedCap> caps() const noexcept {
    if (cap_count == 0) {
      return {};
    }

    const auto* base = reinterpret_cast<const std::byte*>(this) + cap_offset;
    return {reinterpret_cast<const NamedCap*>(base), cap_count};
  }

  [[nodiscard]] std::span<const sys::BootInfo::PciConfig> pci_configs() const noexcept {
    if (pci_config_count == 0) {
      return {};
    }

    const auto* base = reinterpret_cast<const std::byte*>(this) + pci_config_offset;
    return {reinterpret_cast<const sys::BootInfo::PciConfig*>(base), pci_config_count};
  }

  [[nodiscard]] const NamedCap* find_cap_entry(const std::string_view key) const noexcept {
    for (const NamedCap& entry : caps()) {
      if (entry.name_view() == key) {
        return &entry;
      }
    }

    return nullptr;
  }

  [[nodiscard]] bool has_cap(const std::string_view key) const noexcept {
    return find_cap_entry(key) != nullptr;
  }

  [[nodiscard]] sys::CapId find_cap(const std::string_view key) const noexcept {
    const NamedCap* const entry = find_cap_entry(key);
    return entry != nullptr ? entry->cap : sys::NULL_CAP;
  }

  [[nodiscard]] sys::CapId registry_cap() const noexcept { return sys::CapId{registry}; }
};
static_assert(sizeof(StartupInfo) == 88);
static_assert(alignof(StartupInfo) == 8);
static_assert(alignof(StartupInfo::NamedCap) == 4);
static_assert(alignof(sys::BootInfo::PciConfig) == 8);
static_assert(sizeof(StartupInfo) % alignof(StartupInfo::NamedCap) == 0);
static_assert(sizeof(StartupInfo) % alignof(sys::BootInfo::PciConfig) == 0);
static_assert(sizeof(StartupInfo::NamedCap) % alignof(sys::BootInfo::PciConfig) == 0);

// Validates and returns the read-only StartupInfo page passed in RDI, or nullptr if absent.
[[nodiscard]] inline const StartupInfo* startup_info() noexcept {
  const std::uint64_t arg = start_argument();
  if (arg == 0 || !ulib::maths::is_aligned(arg, alignof(StartupInfo))) {
    return nullptr;
  }

  const auto* info = reinterpret_cast<const StartupInfo*>(arg);
  if (info->magic != StartupInfo::MAGIC || info->version != StartupInfo::VERSION ||
      info->size < sizeof(StartupInfo)) {
    return nullptr;
  }

  std::uint64_t cap_end = info->cap_offset;
  if (info->cap_count > 0) {
    const auto cap_bytes =
        ulib::maths::checked_mul<std::uint64_t>(info->cap_count, sizeof(StartupInfo::NamedCap));
    const auto end = cap_bytes
                         ? ulib::maths::checked_add<std::uint64_t>(info->cap_offset, *cap_bytes)
                         : std::nullopt;
    if (info->cap_offset < sizeof(StartupInfo) ||
        !ulib::maths::is_aligned(info->cap_offset, alignof(StartupInfo::NamedCap)) || !end ||
        *end > info->size) {
      return nullptr;
    }

    cap_end = *end;
  }

  std::uint64_t pci_end = info->pci_config_offset;
  if (info->pci_config_count > 0) {
    const auto pci_bytes = ulib::maths::checked_mul<std::uint64_t>(
        info->pci_config_count, sizeof(sys::BootInfo::PciConfig));
    const auto end =
        pci_bytes ? ulib::maths::checked_add<std::uint64_t>(info->pci_config_offset, *pci_bytes)
                  : std::nullopt;

    const auto offset = info->pci_config_offset;

    const bool valid_offset = offset >= sizeof(StartupInfo) &&
                              ulib::maths::is_aligned(offset, alignof(sys::BootInfo::PciConfig));

    if (!valid_offset || !end || *end > info->size) [[unlikely]] {
      return nullptr;
    }

    pci_end = *end;
  }

  if (info->cap_count > 0 && info->pci_config_count > 0 && info->cap_offset < pci_end &&
      info->pci_config_offset < cap_end) {
    return nullptr;
  }

  if (info->has_framebuffer() && !validate_framebuffer(info->framebuffer)) [[unlikely]] {
    return nullptr;
  }

  return info;
}
}  // namespace user::rt