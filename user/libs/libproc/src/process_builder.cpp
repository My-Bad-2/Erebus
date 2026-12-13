#include "rt/process_builder.hpp"

#include <string.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <maths.hpp>
#include <utility>

#include "sys/syscalls.hpp"

namespace user::rt {
namespace {
namespace maths = ulib::maths;
constexpr std::size_t PAGE_SIZE = 4096;
}  // namespace

ProcessBuilder::ProcessBuilder(ProcessBuilder&& other) noexcept
    : m_process(std::exchange(other.m_process, sys::NULL_CAP)),
      m_entry(std::exchange(other.m_entry, 0)),
      m_name(other.m_name),
      m_name_len(std::exchange(other.m_name_len, 0)),
      m_error(std::exchange(other.m_error, sys::Error::Success)),
      m_registry(std::exchange(other.m_registry, sys::NULL_CAP)),
      m_rsdp_phys(std::exchange(other.m_rsdp_phys, 0)),
      m_caps(std::move(other.m_caps)),
      m_pci(std::move(other.m_pci)),
      m_framebuffer(std::exchange(other.m_framebuffer, {})) {}

ProcessBuilder& ProcessBuilder::operator=(ProcessBuilder&& other) noexcept {
  if (this != &other) {
    cleanup();
    m_process = std::exchange(other.m_process, sys::NULL_CAP);
    m_entry = std::exchange(other.m_entry, 0);
    m_name = other.m_name;
    m_name_len = std::exchange(other.m_name_len, 0);
    m_error = std::exchange(other.m_error, sys::Error::Success);
    m_registry = std::exchange(other.m_registry, sys::NULL_CAP);
    m_rsdp_phys = std::exchange(other.m_rsdp_phys, 0);
    m_caps = std::move(other.m_caps);
    m_pci = std::move(other.m_pci);
    m_framebuffer = std::exchange(other.m_framebuffer, {});
  }

  return *this;
}

ProcessBuilder::~ProcessBuilder() noexcept { cleanup(); }

void ProcessBuilder::cleanup() noexcept {
  if (!m_process.is_null()) {
    (void)sys::proc::exit(-1, m_process);
    (void)sys::cap::remove(sys::NULL_CAP, m_process);
    m_process = sys::NULL_CAP;
  }
}

sys::Result<ProcessBuilder> ProcessBuilder::create(std::string_view name,
                                                   std::span<const std::byte> elf_image) noexcept {
  auto proc = sys::proc::create(name);
  if (!proc) [[unlikely]] {
    return std::unexpected(proc.error());
  }

  ProcessBuilder builder{};
  builder.m_process = *proc;
  builder.m_name_len = std::min(name.size(), MAX_NAME_LEN - 1);
  ulib::memcpy(builder.m_name.data(), name.data(), builder.m_name_len);
  builder.m_name[builder.m_name_len] = '\0';

  auto entry = elf::load_into(*proc, elf_image);
  if (!entry) [[unlikely]] {
    return std::unexpected(entry.error());
  }

  builder.m_entry = *entry;
  return builder;
}

ProcessBuilder& ProcessBuilder::with_fault_endpoint(sys::CapId endpoint,
                                                    std::uint64_t badge) noexcept {
  if (m_process.is_null()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  if (m_error != sys::Error::Success || endpoint.is_null()) {
    return *this;
  }

  auto res = sys::thread::configure(m_process, sys::NULL_CAP, endpoint, badge);
  if (!res) [[unlikely]] {
    m_error = res.error();
  }

  return *this;
}

ProcessBuilder& ProcessBuilder::with_registry(sys::CapId endpoint, sys::CapRights mask,
                                              std::uint64_t badge) noexcept {
  if (m_process.is_null()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  if (m_error != sys::Error::Success || endpoint.is_null()) {
    return *this;
  }

  if (!m_registry.is_null()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  const auto granted = sys::proc::grant(m_process, endpoint, mask, badge);
  if (!granted) [[unlikely]] {
    m_error = granted.error();
    return *this;
  }

  m_registry = *granted;
  return *this;
}

ProcessBuilder& ProcessBuilder::grant_cap(std::string_view name, sys::CapId cap,
                                          sys::CapRights mask, std::uint64_t badge,
                                          std::uint32_t flags) noexcept {
  if (m_process.is_null()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  if (m_error != sys::Error::Success || cap.is_null()) {
    return *this;
  }

  if (name.empty() || name.size() >= StartupInfo::NamedCap::MAX_NAME ||
      name.find('\0') != std::string_view::npos) [[unlikely]] {
    m_error = sys::Error::InvalidArgument;
    return *this;
  }

  for (const StartupInfo::NamedCap& existing : m_caps.view()) {
    if (existing.name_view() == name) [[unlikely]] {
      m_error = sys::Error::InvalidState;
      return *this;
    }
  }

  if (!m_caps.reserve(m_caps.size() + 1)) [[unlikely]] {
    m_error = sys::Error::OutOfMemory;
    return *this;
  }

  auto granted = sys::proc::grant(m_process, cap, mask, badge);
  if (!granted) [[unlikely]] {
    m_error = granted.error();
    return *this;
  }

  StartupInfo::NamedCap entry{};
  ulib::memcpy(entry.name, name.data(), name.size());
  entry.name[name.size()] = '\0';
  entry.cap = *granted;
  entry.flags = flags;
  (void)m_caps.push_back(entry);

  return *this;
}

ProcessBuilder& ProcessBuilder::grant_pci_configs(const sys::BootInfo& bi,
                                                  sys::CapRights mask) noexcept {
  if (m_process.is_null()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  if (m_error != sys::Error::Success || bi.pci_config_count == 0) {
    return *this;
  }

  const auto pci_bytes = ulib::maths::checked_mul<std::uint64_t>(bi.pci_config_count,
                                                                 sizeof(sys::BootInfo::PciConfig));
  const auto pci_end =
      pci_bytes ? ulib::maths::checked_add<std::uint64_t>(bi.pci_config_offset, *pci_bytes)
                : std::nullopt;
  if (bi.magic != sys::BootInfo::MAGIC || bi.version != sys::BootInfo::VERSION ||
      bi.size < sizeof(sys::BootInfo) || bi.pci_config_offset < sizeof(sys::BootInfo) ||
      !ulib::maths::is_aligned(bi.pci_config_offset, alignof(sys::BootInfo::PciConfig)) ||
      !pci_end || *pci_end > bi.size) [[unlikely]] {
    m_error = sys::Error::InvalidArgument;
    return *this;
  }

  const std::span<const sys::BootInfo::PciConfig> configs = bi.pci_config();
  const auto needed = maths::checked_add(m_pci.size(), configs.size());
  if (!needed || !m_pci.reserve(*needed)) [[unlikely]] {
    m_error = sys::Error::OutOfMemory;
    return *this;
  }

  for (const sys::BootInfo::PciConfig& cfg : configs) {
    if (cfg.mmio.is_null()) [[unlikely]] {
      m_error = sys::Error::InvalidArgument;
      return *this;
    }

    const auto granted = sys::proc::grant(m_process, cfg.mmio, mask);
    if (!granted) [[unlikely]] {
      m_error = granted.error();
      return *this;
    }

    sys::BootInfo::PciConfig child_cfg = cfg;
    child_cfg.mmio = *granted;
    (void)m_pci.push_back(child_cfg);
  }

  return *this;
}

sys::Result<elf::Spawned> ProcessBuilder::spawn() && noexcept {
  if (m_process.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (m_error != sys::Error::Success) [[unlikely]] {
    return std::unexpected(m_error);
  }

  constexpr std::size_t cap_offset = sizeof(StartupInfo);
  const auto cap_bytes = maths::checked_mul(m_caps.size(), sizeof(StartupInfo::NamedCap));
  const auto pci_offset = cap_bytes ? maths::checked_add(cap_offset, *cap_bytes) : std::nullopt;
  const auto pci_bytes = maths::checked_mul(m_pci.size(), sizeof(sys::BootInfo::PciConfig));
  const auto total_bytes =
      (pci_offset && pci_bytes) ? maths::checked_add(*pci_offset, *pci_bytes) : std::nullopt;

  const auto vmo_bytes =
      total_bytes ? maths::align_up_checked(*total_bytes, PAGE_SIZE) : std::nullopt;
  if (!vmo_bytes || *total_bytes > ~0u) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  const StartupInfo info{
      .magic = StartupInfo::MAGIC,
      .version = StartupInfo::VERSION,
      .size = static_cast<std::uint32_t>(*total_bytes),
      .registry = m_registry,
      .cap_count = static_cast<std::uint32_t>(m_caps.size()),
      .cap_offset = static_cast<std::uint32_t>(cap_offset),
      .pci_config_count = static_cast<std::uint32_t>(m_pci.size()),
      .pci_config_offset = static_cast<std::uint32_t>(*pci_offset),
      .reserved = 0,
      .rsdp_phys = m_rsdp_phys,
      .framebuffer = m_framebuffer,
  };

  auto vmo = sys::cap::create_vmo(*vmo_bytes);
  if (!vmo) [[unlikely]] {
    return std::unexpected(vmo.error());
  }

  auto staging = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite);
  if (!staging) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *vmo);
    return std::unexpected(staging.error());
  }

  auto* dst = static_cast<std::byte*>(*staging);
  ulib::memcpy(dst, &info, sizeof(info));
  if (*cap_bytes > 0) {
    ulib::memcpy(dst + cap_offset, m_caps.view().data(), *cap_bytes);
  }

  if (*pci_bytes > 0) {
    ulib::memcpy(dst + *pci_offset, m_pci.view().data(), *pci_bytes);
  }

  (void)sys::mem::unmap(*staging);

  auto child_info = sys::mem::map_object(*vmo, sys::AccessFlags::Read, 0, 0, nullptr, m_process);
  (void)sys::cap::remove(sys::NULL_CAP, *vmo);
  if (!child_info) [[unlikely]] {
    return std::unexpected(child_info.error());
  }

  const std::string_view name{m_name.data(), m_name_len};
  const auto entry_fn = reinterpret_cast<void (*)(std::uint64_t)>(m_entry);
  auto thread =
      sys::thread::spawn(name, entry_fn, reinterpret_cast<std::uint64_t>(*child_info), m_process);
  if (!thread) [[unlikely]] {
    return std::unexpected(thread.error());
  }

  return elf::Spawned{
      .process = std::exchange(m_process, sys::NULL_CAP),
      .thread = *thread,
      .entry = m_entry,
  };
}

ProcessBuilder& ProcessBuilder::with_rsdp(std::uint64_t rsdp_phys) noexcept {
  if (m_process.is_null()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  if (m_error != sys::Error::Success || rsdp_phys == 0) {
    return *this;
  }

  if (m_rsdp_phys != 0) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  m_rsdp_phys = rsdp_phys;
  return *this;
}

ProcessBuilder& ProcessBuilder::with_framebuffer(const sys::BootInfo& bi,
                                                 sys::CapRights mask) noexcept {
  if (m_process.is_null()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  if (m_error != sys::Error::Success || !bi.has_framebuffer()) {
    return *this;
  }

  if (m_framebuffer.valid()) [[unlikely]] {
    m_error = sys::Error::InvalidState;
    return *this;
  }

  const auto& fb = bi.framebuffer;
  if (bi.magic != sys::BootInfo::MAGIC || bi.version != sys::BootInfo::VERSION ||
      bi.size < sizeof(sys::BootInfo) || !validate_framebuffer(fb)) [[unlikely]] {
    m_error = sys::Error::InvalidArgument;
    return *this;
  }

  const auto granted = sys::proc::grant(m_process, fb.mmio, mask);
  if (!granted) [[unlikely]] {
    m_error = granted.error();
    return *this;
  }

  m_framebuffer = fb;
  m_framebuffer.mmio = *granted;
  return *this;
}
}  // namespace user::rt