#pragma once

#include <array>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rt/elf.hpp"
#include "rt/startup.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::rt {
class ProcessBuilder {
 public:
  static constexpr std::size_t MAX_NAME_LEN = 32;

  [[nodiscard]] static sys::Result<ProcessBuilder> create(
      std::string_view name, std::span<const std::byte> elf_image) noexcept;

  ProcessBuilder(const ProcessBuilder&) = delete;
  ProcessBuilder& operator=(const ProcessBuilder&) = delete;
  ProcessBuilder(ProcessBuilder&& other) noexcept;
  ProcessBuilder& operator=(ProcessBuilder&& other) noexcept;
  ~ProcessBuilder() noexcept;

  // Attaches a process-wide fault endpoint inherited by all threads spawned in the child.
  ProcessBuilder& with_fault_endpoint(sys::CapId endpoint, std::uint64_t badge = 0) noexcept;

  // Grants the service registry endpoint (default: ClientCall | Grant so the child can register
  // its own endpoints and look up others).
  ProcessBuilder& with_registry(sys::CapId endpoint,
                                sys::CapRights mask = sys::CapRights::ClientCall |
                                                      sys::CapRights::Grant,
                                std::uint64_t badge = 0) noexcept;

  // Grants a named capability into the child's CSpace and records it in StartupInfo.
  // Passing NULL_CAP is a no-op (useful for optional caps like BootInfo::iommu).
  ProcessBuilder& grant_cap(std::string_view name, sys::CapId cap,
                            sys::CapRights mask = sys::CapRights::All, std::uint64_t badge = 0,
                            std::uint32_t flags = 0) noexcept;

  // Grants all PCI ECAM MmioRegion windows from BootInfo into the child's CSpace.
  ProcessBuilder& grant_pci_configs(const sys::BootInfo& bi,
                                    sys::CapRights mask = sys::CapRights::ReadWrite |
                                                          sys::CapRights::Mint) noexcept;

  // Maps the read-only StartupInfo page into the child and starts its initial thread.
  [[nodiscard]] sys::Result<elf::Spawned> spawn() && noexcept;

  // Passes the physical RSDP address in StartupInfo (for the ACPI service only).
  ProcessBuilder& with_rsdp(std::uint64_t rsdp_phys) noexcept;

  ProcessBuilder& with_framebuffer(const sys::BootInfo& bi,
                                   sys::CapRights mask = sys::CapRights::ReadWrite) noexcept;

  [[nodiscard]] sys::Error error() const noexcept { return m_error; }
  [[nodiscard]] bool ok() const noexcept {
    return !m_process.is_null() && m_error == sys::Error::Success;
  }

 private:
  ProcessBuilder() noexcept = default;
  void cleanup() noexcept;

  sys::CapId m_process{sys::NULL_CAP};
  std::uint64_t m_entry{0};
  std::array<char, MAX_NAME_LEN> m_name{};
  std::size_t m_name_len{0};

  sys::Error m_error{sys::Error::Success};
  sys::CapId m_registry{sys::NULL_CAP};
  std::uint64_t m_rsdp_phys{0};
  ulib::Vector<StartupInfo::NamedCap> m_caps{};
  ulib::Vector<sys::BootInfo::PciConfig> m_pci{};
  sys::BootInfo::Framebuffer m_framebuffer{};
};
}  // namespace user::rt