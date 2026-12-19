#pragma once

#include <containers/vector.hpp>
#include <cstdint>

#include "pci/caps.hpp"
#include "pci/ecam.hpp"
#include "pci/regs.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "sys/syscalls.hpp"

namespace user::pci {
struct DomainRequest {
  bool first_stage{false};
  bool enable_ats{false};
  std::uint32_t pasid{sys::dev::NO_PASID};
  bool pasid_exec{false};
  bool pasid_priv{false};
  bool nested{false};
  std::uint64_t first_stage_root{0};
  std::uint8_t gcr3_levels{0};
  bool untagged_first_stage{false};
};

// Manages IOMMU domains, PCIe ATS, and PASID state for a single claimed PCI function.
class DeviceIommu {
  struct Attachment {
    sys::CapId domain{sys::NULL_CAP};  // Root cap held by pci.elf for revocation on teardown.
    std::uint32_t pasid{sys::dev::NO_PASID};
  };

  ulib::Vector<Attachment> m_attachments{};
  bool m_ats_enabled{false};
  bool m_pasid_enabled{false};
  bool m_pasid_exec{false};
  bool m_pasid_priv{false};

  void drop_caps_only() noexcept;

 public:
  DeviceIommu() noexcept = default;
  DeviceIommu(const DeviceIommu&) = delete;
  DeviceIommu& operator=(const DeviceIommu&) = delete;
  DeviceIommu(DeviceIommu&& other) noexcept;
  DeviceIommu& operator=(DeviceIommu&& other) noexcept;
  ~DeviceIommu() noexcept;

  [[nodiscard]] bool has_attachments() const noexcept { return !m_attachments.empty(); }

  // Creates a DmaDomain, enables ATS/PASID in config space if requested, attaches `bdf`, and
  // returns a minted capability (ReadWrite | Manage) for the driver to map/unmap/flush DMA.
  [[nodiscard]] sys::Result<sys::CapId> attach(const EcamSpace& ecam, sys::CapId iommu_cap, Bdf bdf,
                                               const DeviceCapabilities& caps,
                                               const DomainRequest& req) noexcept;

  // Re-enables ATS/PASID config space state after a device reset (FLR / D3hot->D0).
  void resync_after_reset(const EcamSpace& ecam, Bdf bdf,
                          const DeviceCapabilities& caps) const noexcept;

  // Revokes driver caps, disables ATS/PASID in config space, and detaches/removes all domains.
  void detach_all(const EcamSpace& ecam, sys::CapId iommu_cap, Bdf bdf,
                  const DeviceCapabilities& caps) noexcept;
};
}  // namespace user::pci