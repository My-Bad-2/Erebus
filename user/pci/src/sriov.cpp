#include "sriov.hpp"

#include <cstdint>

#include "chrono.hpp"
#include "sys/syscalls.hpp"

namespace user::pci {
namespace {
using namespace ulib::literals;
constexpr std::uint64_t ONE_MS = (1_ms).to_ns();

constexpr std::uint16_t SRIOV_CTRL_OFFSET = 0x08;
constexpr std::uint16_t SRIOV_CTRL_VFE = 1u << 0;
constexpr std::uint16_t SRIOV_CTRL_VF_MSE = 1u << 3;
constexpr std::uint16_t SRIOV_CTRL_ARI = 1u << 4;
constexpr std::uint16_t SRIOV_NUM_VFS_OFFSET = 0x10;
constexpr std::uint16_t SRIOV_FIRST_VF_OFFSET = 0x14;
constexpr std::uint16_t SRIOV_VF_STRIDE_OFFSET = 0x16;
constexpr std::uint16_t SRIOV_SUPP_PAGE_SIZES = 0x1C;
constexpr std::uint16_t SRIOV_SYS_PAGE_SIZE = 0x20;
constexpr std::uint16_t SRIOV_VF_BAR0 = 0x24;
constexpr std::uint32_t SRIOV_PAGE_4K_BIT = 1u << 0;
}  // namespace

sys::Result<void> configure_sriov(const EcamSpace& ecam, Bdf pf_bdf, const DeviceCapabilities& caps,
                                  std::uint16_t num_vfs, ulib::Vector<Bdf>& out_vf_bdfs) noexcept {
  if (!caps.sriov.present()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  if (num_vfs > caps.sriov.total_vfs) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  if (num_vfs > 0 && !out_vf_bdfs.reserve(num_vfs)) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  out_vf_bdfs.clear();
  const std::uint16_t ctrl_reg = caps.sriov.offset + SRIOV_CTRL_OFFSET;
  const std::uint16_t num_reg = caps.sriov.offset + SRIOV_NUM_VFS_OFFSET;

  const auto cleanup_hw = [&]() noexcept {
    (void)ecam.modify<std::uint16_t>(pf_bdf, ctrl_reg, [](std::uint16_t v) {
      return static_cast<std::uint16_t>(v & ~(SRIOV_CTRL_VFE | SRIOV_CTRL_VF_MSE));
    });
    (void)ecam.write<std::uint16_t>(pf_bdf, num_reg, 0);
  };

  // Clear VFE and VF_MSE first before changing NumVFs.
  auto res = ecam.modify<std::uint16_t>(pf_bdf, ctrl_reg, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v & ~(SRIOV_CTRL_VFE | SRIOV_CTRL_VF_MSE));
  });

  if (!res) [[unlikely]] {
    return res;
  }

  if (num_vfs == 0) {
    (void)ecam.write<std::uint16_t>(pf_bdf, num_reg, 0);
    return {};
  }

  // Ensure 4 KiB System Page Size is supported and configured before enabling VFs.
  const auto supp_pg = ecam.read<std::uint32_t>(pf_bdf, caps.sriov.offset + SRIOV_SUPP_PAGE_SIZES);
  if (!supp_pg || (*supp_pg & SRIOV_PAGE_4K_BIT) == 0) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  res = ecam.write<std::uint32_t>(pf_bdf, caps.sriov.offset + SRIOV_SYS_PAGE_SIZE,
                                  SRIOV_PAGE_4K_BIT);
  if (!res) [[unlikely]] {
    return res;
  }

  res = ecam.write<std::uint16_t>(pf_bdf, num_reg, num_vfs);
  if (!res) [[unlikely]] {
    return res;
  }

  bool has_vf_bars = false;
  for (std::uint16_t b = 0; b < 6; ++b) {
    const auto bar_val = ecam.read<std::uint32_t>(
        pf_bdf, static_cast<std::uint16_t>(caps.sriov.offset + SRIOV_VF_BAR0 + b * 4u));
    if (bar_val && (*bar_val & ~0xFu) != 0) {
      has_vf_bars = true;
      break;
    }
  }

  const bool use_ari = caps.ari.present();
  res = ecam.modify<std::uint16_t>(pf_bdf, ctrl_reg, [use_ari, has_vf_bars](std::uint16_t v) {
    v |= SRIOV_CTRL_VFE;
    if (has_vf_bars) {
      v |= SRIOV_CTRL_VF_MSE;
    }
    if (use_ari) {
      v |= SRIOV_CTRL_ARI;
    }
    return v;
  });

  if (!res) [[unlikely]] {
    cleanup_hw();
    return res;
  }

  // PCIe SR-IOV Spec 3.3.3.1: 100 ms mandatory wait before accessing newly enabled VFs.
  (void)sys::time::sleep_for(100 * ONE_MS);

  // Re-read First VF Offset and VF Stride since hardware may adjust them after NumVFs / ARI.
  const auto vf_off = ecam.read<std::uint16_t>(pf_bdf, caps.sriov.offset + SRIOV_FIRST_VF_OFFSET);
  const auto vf_stride = ecam.read<std::uint16_t>(pf_bdf, caps.sriov.offset + SRIOV_VF_STRIDE_OFFSET);
  if (!vf_off || !vf_stride || *vf_off == 0 || (num_vfs > 1 && *vf_stride == 0)) [[unlikely]] {
    cleanup_hw();
    return std::unexpected(sys::Error::InvalidState);
  }

  const std::uint32_t pf_rid = (std::uint32_t{pf_bdf.bus} << 8) | pf_bdf.ari_function();
  for (std::uint16_t i = 0; i < num_vfs; ++i) {
    const std::uint32_t vf_rid = pf_rid + *vf_off + std::uint32_t{i} * *vf_stride;
    if (vf_rid > 0xFFFFu) [[unlikely]] {
      out_vf_bdfs.clear();
      cleanup_hw();
      return std::unexpected(sys::Error::OutOfBounds);
    }

    const Bdf vf_bdf = Bdf::from_ari(pf_bdf.segment, static_cast<std::uint8_t>(vf_rid >> 8),
                                     static_cast<std::uint8_t>(vf_rid & 0xFF));
    if (!ecam.has_function(vf_bdf)) [[unlikely]] {
      out_vf_bdfs.clear();
      cleanup_hw();
      return std::unexpected(sys::Error::OutOfBounds);
    }

    (void)out_vf_bdfs.push_back(vf_bdf);
  }

  return {};
}
}  // namespace user::pci