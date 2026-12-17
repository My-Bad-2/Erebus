#include "pci/iommu.hpp"

#include <cstdint>
#include <utility>

namespace user::pci {
namespace {
constexpr std::uint16_t ATS_CTRL_OFFSET = 6;
constexpr std::uint16_t ATS_CTRL_STU_MASK = 0x1Fu;
constexpr std::uint16_t ATS_CTRL_ENABLE = 1u << 15;

constexpr std::uint16_t PASID_CTRL_OFFSET = 6;
constexpr std::uint16_t PASID_CTRL_ENABLE = 1u << 0;
constexpr std::uint16_t PASID_CTRL_EXEC = 1u << 1;
constexpr std::uint16_t PASID_CTRL_PRIV = 1u << 2;

void set_ats_enable(const EcamSpace& ecam, Bdf bdf, const AtsCap& ats, bool enable) noexcept {
  if (!ats.present()) {
    return;
  }

  (void)ecam.modify<std::uint16_t>(
      bdf, ats.offset + ATS_CTRL_OFFSET, [enable](std::uint16_t v) -> std::uint16_t {
        // STU=0 specifies 4 KiB minimum translation unit matching OS page size.
        return enable ? static_cast<std::uint16_t>((v & ~ATS_CTRL_STU_MASK) | ATS_CTRL_ENABLE)
                      : static_cast<std::uint16_t>(v & ~ATS_CTRL_ENABLE);
      });
}

void set_pasid_enable(const EcamSpace& ecam, Bdf bdf, const PasidCap& pasid, bool enable, bool exec,
                      bool priv) noexcept {
  if (!pasid.present()) {
    return;
  }

  (void)ecam.modify<std::uint16_t>(
      bdf, pasid.offset + PASID_CTRL_OFFSET,
      [enable, exec, priv, &pasid](std::uint16_t v) -> std::uint16_t {
        if (!enable) {
          return static_cast<std::uint16_t>(
              v & ~(PASID_CTRL_ENABLE | PASID_CTRL_EXEC | PASID_CTRL_PRIV));
        }

        v |= PASID_CTRL_ENABLE;
        if (exec && pasid.exec_permission) v |= PASID_CTRL_EXEC;
        if (priv && pasid.privileged_mode) v |= PASID_CTRL_PRIV;
        return v;
      });
}
}  // namespace

DeviceIommu::DeviceIommu(DeviceIommu&& other) noexcept
    : m_attachments(std::move(other.m_attachments)),
      m_ats_enabled(std::exchange(other.m_ats_enabled, false)),
      m_pasid_enabled(std::exchange(other.m_pasid_enabled, false)),
      m_pasid_exec(std::exchange(other.m_pasid_exec, false)),
      m_pasid_priv(std::exchange(other.m_pasid_priv, false)) {}

DeviceIommu& DeviceIommu::operator=(DeviceIommu&& other) noexcept {
  if (this != &other) {
    drop_caps_only();
    m_attachments = std::move(other.m_attachments);
    m_ats_enabled = std::exchange(other.m_ats_enabled, false);
    m_pasid_enabled = std::exchange(other.m_pasid_enabled, false);
    m_pasid_exec = std::exchange(other.m_pasid_exec, false);
    m_pasid_priv = std::exchange(other.m_pasid_priv, false);
  }

  return *this;
}

DeviceIommu::~DeviceIommu() noexcept { drop_caps_only(); }

void DeviceIommu::drop_caps_only() noexcept {
  for (const Attachment& att : m_attachments.view()) {
    (void)sys::cap::revoke(sys::NULL_CAP, att.domain);
    (void)sys::cap::remove(sys::NULL_CAP, att.domain);
  }

  m_attachments.clear();
  m_ats_enabled = false;
  m_pasid_enabled = false;
  m_pasid_exec = false;
  m_pasid_priv = false;
}

sys::Result<sys::CapId> DeviceIommu::attach(const EcamSpace& ecam, sys::CapId iommu_cap, Bdf bdf,
                                            const DeviceCapabilities& caps,
                                            const DomainRequest& req) noexcept {
  if (iommu_cap.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  // Reject duplicated PASID (or duplicate untagged) attachments on the same function.
  for (const Attachment& att : m_attachments.view()) {
    if (att.pasid == req.pasid) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }
  }

  // Validate ATS request.
  if (req.enable_ats && !caps.ats.present()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  // Every attachment on a function must agree on ATS (see sys::dev::AttachOptions).
  if (!m_attachments.empty() && req.enable_ats != m_ats_enabled) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  // Validate PASID request.
  if (req.pasid != sys::dev::NO_PASID) {
    if (!caps.pasid.present() || caps.pasid.max_pasid_width > 20) [[unlikely]] {
      return std::unexpected(sys::Error::NotImplemented);
    }

    if ((req.pasid_exec && !caps.pasid.exec_permission) ||
        (req.pasid_priv && !caps.pasid.privileged_mode)) [[unlikely]] {
      return std::unexpected(sys::Error::NotImplemented);
    }

    if (m_pasid_enabled && (req.pasid_exec != m_pasid_exec || req.pasid_priv != m_pasid_priv))
        [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    const auto max_pasids = 1u << caps.pasid.max_pasid_width;
    if (req.pasid >= max_pasids) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }
  }

  const auto domain = sys::dev::domain_create(iommu_cap, req.first_stage);
  if (!domain) [[unlikely]] {
    return std::unexpected(domain.error());
  }

  const sys::dev::AttachOptions opts{
      .device_iotlb = req.enable_ats,
      .ats_queue_depth = req.enable_ats ? caps.ats.queue_depth : static_cast<std::uint8_t>(0),
      .pasid = req.pasid,
      .nested = req.nested,
      .first_stage_root = req.first_stage_root,
      .gcr3_levels = req.gcr3_levels,
      .untagged_first_stage = req.untagged_first_stage,
  };

  const auto res = sys::dev::domain_attach(*domain, iommu_cap, bdf.packed(), opts);
  if (!res) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *domain);
    return std::unexpected(res.error());
  }

  // Mint a revocable handle for the claiming driver; pci.elf retains the root domain.
  const auto driver_cap = sys::cap::copy(sys::NULL_CAP, *domain, sys::NULL_CAP,
                                         sys::CapRights::ReadWrite | sys::CapRights::Manage);
  if (!driver_cap) [[unlikely]] {
    (void)sys::dev::domain_detach(*domain, iommu_cap, bdf.packed(), req.pasid);
    (void)sys::cap::remove(sys::NULL_CAP, *domain);
    return std::unexpected(driver_cap.error());
  }

  const Attachment attachment{.domain = *domain, .pasid = req.pasid};
  if (!m_attachments.push_back(attachment)) {
    (void)sys::cap::remove(sys::NULL_CAP, *driver_cap);
    (void)sys::dev::domain_detach(*domain, iommu_cap, bdf.packed(), req.pasid);
    (void)sys::cap::remove(sys::NULL_CAP, *domain);
    return std::unexpected(sys::Error::OutOfMemory);
  }

  // Enable hardware ATS / PASID only after the IOMMU domain is attached.
  if (req.enable_ats && !m_ats_enabled) {
    set_ats_enable(ecam, bdf, caps.ats, true);
    m_ats_enabled = true;
  }

  if (req.pasid != sys::dev::NO_PASID && !m_pasid_enabled) {
    set_pasid_enable(ecam, bdf, caps.pasid, true, req.pasid_exec, req.pasid_priv);
    m_pasid_enabled = true;
    m_pasid_exec = req.pasid_exec;
    m_pasid_priv = req.pasid_priv;
  }

  return *driver_cap;
}

void DeviceIommu::resync_after_reset(const EcamSpace& ecam, Bdf bdf,
                                     const DeviceCapabilities& caps) const noexcept {
  if (m_ats_enabled) {
    set_ats_enable(ecam, bdf, caps.ats, true);
  }

  if (m_pasid_enabled) {
    set_pasid_enable(ecam, bdf, caps.pasid, true, m_pasid_exec, m_pasid_priv);
  }
}

void DeviceIommu::detach_all(const EcamSpace& ecam, sys::CapId iommu_cap, Bdf bdf,
                             const DeviceCapabilities& caps) noexcept {
  // Revoke driver caps first so drivers cannot populate new mappings while disabling/detaching.
  for (const Attachment& att : m_attachments.view()) {
    (void)sys::cap::revoke(sys::NULL_CAP, att.domain);
  }

  if (m_ats_enabled) {
    set_ats_enable(ecam, bdf, caps.ats, false);
    m_ats_enabled = false;
  }

  if (m_pasid_enabled) {
    set_pasid_enable(ecam, bdf, caps.pasid, false, false, false);
    m_pasid_enabled = false;
    m_pasid_exec = false;
    m_pasid_priv = false;
  }

  for (const Attachment& att : m_attachments.view()) {
    if (!iommu_cap.is_null()) {
      (void)sys::dev::domain_detach(att.domain, iommu_cap, bdf.packed(), att.pasid);
    }

    (void)sys::cap::remove(sys::NULL_CAP, att.domain);
  }

  m_attachments.clear();
}
}  // namespace user::pci