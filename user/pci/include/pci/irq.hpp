#pragma once

#include <containers/vector.hpp>
#include <cstdint>

#include "pci/bar.hpp"
#include "pci/caps.hpp"
#include "pci/ecam.hpp"
#include "pci/regs.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::pci {
enum class IrqMode : std::uint8_t {
  None = 0,
  Msix = 1,
  Msi = 2,
  Gsi = 3,
};

// Manages interrupt allocation, hardware vector programming, masking, live CPU migration, and
// atomic revocation for a single claimed PCI function.
class DeviceIrq {
  struct VectorEntry {
    std::uint16_t index{0};  // MSI-X table slot (or 0 for MSI / GSI).
    sys::CapId root_irq{sys::NULL_CAP};
    bool masked{false};
  };

  IrqMode m_mode{IrqMode::None};
  ulib::Vector<VectorEntry> m_vectors{};
  std::uint32_t m_msi_count{0};
  std::uint32_t m_msi_mask{0};

  // MSI-X table mapping held privately inside pci.elf (never exposed writable to drivers).
  sys::CapId m_msix_mmio{sys::NULL_CAP};
  void* m_msix_map_base{nullptr};
  volatile std::byte* m_msix_table{nullptr};
  std::uint16_t m_msix_table_size{0};

  void cleanup_msix_mapping() noexcept;
  [[nodiscard]] sys::Result<void> init_msix_table(const EcamSpace& ecam, Bdf bdf,
                                                  sys::CapId device_memory, const BarSet& bars,
                                                  const MsixCap& msix) noexcept;
  void write_msix_entry(std::uint16_t index, std::uint64_t addr, std::uint32_t data,
                        bool masked) const noexcept;
  void write_msix_mask(std::uint16_t index, bool masked) const noexcept;

  [[nodiscard]] static sys::Result<void> program_msi_config(const EcamSpace& ecam, Bdf bdf,
                                                            const MsiCap& msi, std::uint64_t addr,
                                                            std::uint32_t data,
                                                            std::uint8_t mme_log2,
                                                            std::uint32_t mask_bits) noexcept;

  [[nodiscard]] VectorEntry* find_vector(std::uint16_t index) noexcept;

 public:
  DeviceIrq() noexcept = default;
  DeviceIrq(const DeviceIrq&) = delete;
  DeviceIrq& operator=(const DeviceIrq&) = delete;
  DeviceIrq(DeviceIrq&& other) noexcept;
  DeviceIrq& operator=(DeviceIrq&& other) noexcept;
  ~DeviceIrq() noexcept;

  [[nodiscard]] IrqMode mode() const noexcept { return m_mode; }

  // Allocates and programs MSI-X vector `vector_index` on `target_cpu`.
  // Returns a revocable Irq capability (Read | Manage) for the driver to bind & ack.
  [[nodiscard]] sys::Result<sys::CapId> alloc_msix(const EcamSpace& ecam, Bdf bdf,
                                                   sys::CapId irq_control, sys::CapId device_memory,
                                                   const BarSet& bars,
                                                   const DeviceCapabilities& caps,
                                                   std::uint16_t vector_index,
                                                   std::uint32_t target_cpu = 0) noexcept;

  // Allocates and programs MSI on `target_cpu` (`count` must be a power of 2 <= msi.max_vectors).
  [[nodiscard]] sys::Result<sys::CapId> alloc_msi(const EcamSpace& ecam, Bdf bdf,
                                                  sys::CapId irq_control,
                                                  const DeviceCapabilities& caps,
                                                  std::uint32_t target_cpu = 0,
                                                  std::uint32_t count = 1) noexcept;

  // Allocates a legacy INTx / IOAPIC GSI interrupt handler.
  [[nodiscard]] sys::Result<sys::CapId> alloc_gsi(
      const EcamSpace& ecam, Bdf bdf, sys::CapId irq_control, const DeviceCapabilities& caps,
      std::uint32_t gsi, std::uint32_t target_cpu = 0,
      sys::GsiFlags flags = sys::GsiFlags::Level) noexcept;

  // Live two-phase CPU migration: irq_move() -> reprogram MSI-X/MSI -> irq_move_done().
  [[nodiscard]] sys::Result<void> move_vector(const EcamSpace& ecam, Bdf bdf,
                                              const DeviceCapabilities& caps,
                                              std::uint16_t vector_index,
                                              std::uint32_t new_cpu) noexcept;

  // Masks or unmasks an allocated MSI-X (or PVM-capable MSI) vector.
  [[nodiscard]] sys::Result<void> set_masked(const EcamSpace& ecam, Bdf bdf,
                                             const DeviceCapabilities& caps,
                                             std::uint16_t vector_index, bool masked) noexcept;

  // Disables hardware interrupts on the function, unmaps MSI-X table, and revokes all Irq caps.
  void release_all(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps) noexcept;
};
}  // namespace user::pci