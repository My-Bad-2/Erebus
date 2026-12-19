#pragma once

#include <containers/vector.hpp>
#include <cstdint>
#include <span>

#include "pci/ecam.hpp"
#include "pci/regs.hpp"
#include "sys/errors.hpp"

namespace user::pci {
namespace cap_id {
inline constexpr std::uint8_t PM = 0x01;
inline constexpr std::uint8_t MSI = 0x05;
inline constexpr std::uint8_t VENDOR = 0x09;
inline constexpr std::uint8_t PCIE = 0x10;
inline constexpr std::uint8_t MSIX = 0x11;
}  // namespace cap_id

namespace ext_cap_id {
inline constexpr std::uint16_t AER = 0x0001;
inline constexpr std::uint16_t ACS = 0x000D;
inline constexpr std::uint16_t ARI = 0x000E;
inline constexpr std::uint16_t ATS = 0x000F;
inline constexpr std::uint16_t SRIOV = 0x0010;
inline constexpr std::uint16_t PRI = 0x0013;
inline constexpr std::uint16_t PASID = 0x001B;
}  // namespace ext_cap_id

struct PmCap {
  std::uint8_t offset{0};
  std::uint8_t version{0};
  bool d1_supported{false};
  bool d2_supported{false};
  std::uint8_t pme_support{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct MsiCap {
  std::uint8_t offset{0};
  bool is_64bit{false};
  bool per_vector_masking{false};
  std::uint8_t max_vectors{0};  // 1..32

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct MsixCap {
  std::uint8_t offset{0};
  std::uint16_t table_size{0};  // 1..2048
  std::uint8_t table_bir{0};    // 0..5
  std::uint8_t pba_bir{0};      // 0..5
  std::uint32_t table_offset{0};
  std::uint32_t pba_offset{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
  [[nodiscard]] constexpr std::uint32_t table_bytes() const noexcept {
    return std::uint32_t{table_size} * 16;
  }

  [[nodiscard]] constexpr std::uint32_t pba_bytes() const noexcept {
    return ((std::uint32_t{table_size} + 63) / 64) * 8u;
  }
};

struct PcieCap {
  std::uint8_t offset{0};
  std::uint8_t version{0};
  std::uint8_t port_type{0};
  bool flr_capable{false};
  bool ari_forwarding_supported{false};
  std::uint16_t max_payload_bytes{128};
  std::uint8_t max_link_speed{0};  // Gen 1..6
  std::uint8_t max_link_width{0};  // x1..x32

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct VendorCap {
  std::uint8_t offset{0};
  std::uint8_t length{0};
};

struct AerCap {
  std::uint16_t offset{0};
  std::uint8_t version{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct AcsCap {
  std::uint16_t offset{0};
  std::uint16_t capability{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct AriCap {
  std::uint16_t offset{0};
  std::uint8_t next_function{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct AtsCap {
  std::uint16_t offset{0};
  std::uint8_t queue_depth{0};  // Raw 5-bit field (0 means 32, matching AttachOptions).
  bool page_aligned_request{false};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct SriovCap {
  std::uint16_t offset{0};
  std::uint16_t initial_vfs{0};
  std::uint16_t total_vfs{0};
  std::uint16_t vf_offset{0};
  std::uint16_t vf_stride{0};
  std::uint16_t vf_device_id{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct PriCap {
  std::uint16_t offset{0};
  std::uint32_t max_requests{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct PasidCap {
  std::uint16_t offset{0};
  std::uint8_t max_pasid_width{0};  // 1..20 (supports 2^width PASIDs)
  bool exec_permission{false};
  bool privileged_mode{false};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct DeviceCapabilities {
  PmCap pm{};
  MsiCap msi{};
  MsixCap msix{};
  PcieCap pcie{};
  AerCap aer{};
  AcsCap acs{};
  AriCap ari{};
  AtsCap ats{};
  SriovCap sriov{};
  PriCap pri{};
  PasidCap pasid{};
  ulib::Vector<VendorCap> vendor_caps{};

  [[nodiscard]] static sys::Result<DeviceCapabilities> parse(const EcamSpace& ecam, Bdf bdf,
                                                             std::uint8_t cap_ptr) noexcept;
};
}  // namespace user::pci