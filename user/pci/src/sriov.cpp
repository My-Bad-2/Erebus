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
}  // namespace

sys::Result<void> configure_sriov(const EcamSpace& ecam, Bdf pf_bdf, const DeviceCapabilities& caps,
                                  std::uint16_t num_vfs, ulib::Vector<Bdf>& out_vf_bdfs) noexcept {
  if (!caps.sriov.present()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  if (num_vfs > caps.sriov.total_vfs) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  out_vf_bdfs.clear();
  const std::uint16_t ctrl_reg = caps.sriov.offset + SRIOV_CTRL_OFFSET;
  const std::uint16_t num_reg = caps.sriov.offset + SRIOV_NUM_VFS_OFFSET;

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

  if (!out_vf_bdfs.reserve(num_vfs)) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  res = ecam.write<std::uint16_t>(pf_bdf, num_reg, num_vfs);
  if (!res) [[unlikely]] {
    return res;
  }

  bool use_ari = caps.ari.present();
  res = ecam.modify<std::uint16_t>(pf_bdf, ctrl_reg, [use_ari](std::uint16_t v) {
    v |= SRIOV_CTRL_VFE | SRIOV_CTRL_VF_MSE;
    if (use_ari) v |= SRIOV_CTRL_ARI;
    return v;
  });

  if (!res) [[unlikely]] {
    return res;
  }

  // PCIe SR-IOV Spec 3.3.3.1: 100 ms mandatory wait before accessing newly enabled VFs.
  (void)sys::time::sleep_for(100 * ONE_MS);

  const std::uint16_t pf_rid = (std::uint16_t{pf_bdf.bus} << 8) | pf_bdf.ari_function();
  for (std::uint16_t i = 0; i < num_vfs; ++i) {
    const std::uint16_t vf_rid = pf_rid + caps.sriov.vf_offset + i * caps.sriov.vf_stride;
    const Bdf vf_bdf = Bdf::from_ari(pf_bdf.segment, static_cast<std::uint8_t>(vf_rid >> 8),
                                     static_cast<std::uint8_t>(vf_rid & 0xFF));
    (void)out_vf_bdfs.push_back(vf_bdf);
  }

  return {};
}
}  // namespace user::pci