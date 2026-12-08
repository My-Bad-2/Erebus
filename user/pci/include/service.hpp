#pragma once

#include <cstdint>
#include <vector.hpp>

#include "bar_region.hpp"
#include "ecam.hpp"
#include "iommu.hpp"
#include "irq.hpp"
#include "rt/pci.hpp"
#include "rt/rpc.hpp"
#include "sys/abi.hpp"
#include "topology.hpp"

namespace user::pci {
inline constexpr std::uint64_t DEVICE_BADGE_BIT = 1ul << 63;

class PciService {
  struct Slot {
    bool claimed{false};
    std::uint32_t generation{1};
    std::uint64_t owner_badge{0};
    DeviceBarRegions bars{};
    DeviceIommu iommu{};
    DeviceIrq irq{};
  };

  const EcamSpace& m_ecam;
  const Topology& m_topo;
  sys::CapId m_endpoint;
  sys::CapId m_iommu;
  sys::CapId m_irq_control;
  sys::CapId m_device_memory;
  ulib::Vector<Slot> m_slots{};

  [[nodiscard]] static constexpr std::uint64_t make_badge(std::size_t idx,
                                                          std::uint32_t gen) noexcept {
    return (std::uint64_t{gen} << 16) | (idx + 1) | DEVICE_BADGE_BIT;
  }

  [[nodiscard]] rt::pci::DeviceInfo describe(std::size_t idx) const noexcept;
  [[nodiscard]] std::size_t resolve_badge(std::uint64_t badge) const noexcept;
  [[nodiscard]] static bool is_write_allowed(const DeviceDescriptor& dev, std::uint16_t offset,
                                             std::uint8_t width) noexcept;
  void release_slot(std::size_t idx) noexcept;

  [[nodiscard]] rt::rpc::Reply handle_discovery(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_device(std::size_t idx, const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;

 public:
  PciService(const EcamSpace& ecam, const Topology& topo, sys::CapId endpoint, sys::CapId iommu,
             sys::CapId irq_control, sys::CapId device_memory) noexcept;
  ~PciService() noexcept;

  [[nodiscard]] sys::Result<void> init() noexcept;
  void run() noexcept;
};
}  // namespace user::pci