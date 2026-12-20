#pragma once

#include <atomic>
#include <containers/vector.hpp>
#include <cstdint>

#include "pci/acpi_irq.hpp"
#include "pci/bar_region.hpp"
#include "pci/ecam.hpp"
#include "pci/iommu.hpp"
#include "pci/irq.hpp"
#include "pci/topology.hpp"
#include "rt/pci.hpp"
#include "rt/rpc.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"

namespace user::pci {
inline constexpr std::uint64_t DEVICE_BADGE_BIT = 1ul << 63;
inline constexpr unsigned DEVICE_INDEX_BITS = 31;
inline constexpr std::uint64_t DEVICE_INDEX_MASK = (1ul << DEVICE_INDEX_BITS) - 1;

class PciService {
  struct Slot {
    rt::Mutex lock{};
    std::atomic<bool> claimed{false};
    bool boot_display{false};
    std::atomic<std::uint32_t> generation{1};
    std::uint64_t owner_badge{0};
    DeviceBarRegions bars{};
    DeviceIommu iommu{};
    DeviceIrq irq{};
  };

  const EcamSpace& m_ecam;
  const Topology& m_topo;
  sys::CapId m_endpoint;
  sys::CapId m_raw_endpoint;
  sys::CapId m_iommu;
  sys::CapId m_irq_control;
  sys::CapId m_device_memory;

  // Heap-allocated Slot objects so worker threads hold stable Slot* pointers without reallocation.
  ulib::Vector<Slot*> m_slots{};
  AcpiIrqRouter m_acpi_irq{};

  [[nodiscard]] static constexpr std::uint64_t make_badge(std::size_t idx,
                                                          std::uint32_t gen) noexcept {
    return (std::uint64_t{gen} << DEVICE_INDEX_BITS) | ((idx + 1) & DEVICE_INDEX_MASK) |
           DEVICE_BADGE_BIT;
  }

  [[nodiscard]] rt::pci::DeviceInfo describe(std::size_t idx) const noexcept;
  [[nodiscard]] bool is_write_allowed(const DeviceDescriptor& dev, std::uint16_t offset,
                                      std::uint8_t width) const noexcept;
  void release_slot_locked(std::size_t idx, Slot& slot) const noexcept;

  [[nodiscard]] rt::rpc::Reply handle_raw_config(const rt::rpc::Request& req) const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_discovery(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_device(std::size_t idx, std::uint32_t expected_gen,
                                             const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;

 public:
  PciService(const EcamSpace& ecam, const Topology& topo, sys::CapId endpoint,
             sys::CapId raw_endpoint, sys::CapId iommu, sys::CapId irq_control,
             sys::CapId device_memory) noexcept;
  PciService(const PciService&) = delete;
  PciService& operator=(const PciService&) = delete;
  ~PciService() noexcept;

  [[nodiscard]] sys::Result<void> init() noexcept;
  void run() noexcept;
  void run_raw() const noexcept;
};
}  // namespace user::pci