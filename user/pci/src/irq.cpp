#include "pci/irq.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <maths.hpp>
#include <utility>

namespace user::pci {
namespace {
constexpr std::uint64_t PAGE_SIZE = 4096;

constexpr std::uint16_t MSI_CTRL_OFFSET = 0x02;
constexpr std::uint16_t MSI_CTRL_ENABLE = 1u << 0;
constexpr std::uint16_t MSI_CTRL_MME_MASK = 0x7u << 4;
constexpr std::uint16_t MSI_ADDR_LO_OFFSET = 0x04;
constexpr std::uint16_t MSI_ADDR_HI_OFFSET = 0x08;
constexpr std::uint16_t MSI_DATA_32_OFFSET = 0x08;
constexpr std::uint16_t MSI_DATA_64_OFFSET = 0x0C;
constexpr std::uint16_t MSI_MASK_32_OFFSET = 0x0C;
constexpr std::uint16_t MSI_MASK_64_OFFSET = 0x10;

constexpr std::uint16_t MSIX_CTRL_OFFSET = 0x02;
constexpr std::uint16_t MSIX_CTRL_FUNCTION_MASK = 1u << 14;
constexpr std::uint16_t MSIX_CTRL_ENABLE = 1u << 15;
constexpr std::size_t MSIX_ENTRY_STRIDE = 16;
constexpr std::uint32_t MSIX_VECTOR_MASKED = 1u << 0;

struct MsixTableEntry {
  volatile std::uint32_t addr_lo;
  volatile std::uint32_t addr_hi;
  volatile std::uint32_t data;
  volatile std::uint32_t vector_ctrl;
};
static_assert(sizeof(MsixTableEntry) == MSIX_ENTRY_STRIDE);

void disable_msi_hw(const EcamSpace& ecam, Bdf bdf, const MsiCap& msi) noexcept {
  if (!msi.present()) {
    return;
  }

  (void)ecam.modify<std::uint16_t>(bdf, msi.offset + MSI_CTRL_OFFSET, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v & ~MSI_CTRL_ENABLE);
  });
}

void disable_msix_hw(const EcamSpace& ecam, Bdf bdf, const MsixCap& msix) noexcept {
  if (!msix.present()) {
    return;
  }

  (void)ecam.modify<std::uint16_t>(bdf, msix.offset + MSIX_CTRL_OFFSET, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v & ~MSIX_CTRL_ENABLE);
  });
}

[[nodiscard]] sys::Result<sys::CapId> mint_driver_irq(sys::CapId root_irq) noexcept {
  return sys::cap::copy(sys::NULL_CAP, root_irq, sys::NULL_CAP,
                        sys::CapRights::Read | sys::CapRights::Manage);
}
}  // namespace

DeviceIrq::DeviceIrq(DeviceIrq&& other) noexcept
    : m_mode(std::exchange(other.m_mode, IrqMode::None)),
      m_vectors(std::move(other.m_vectors)),
      m_msi_count(std::exchange(other.m_msi_count, 0)),
      m_msi_mask(std::exchange(other.m_msi_mask, 0)),
      m_msix_mmio(std::exchange(other.m_msix_mmio, sys::NULL_CAP)),
      m_msix_map_base(std::exchange(other.m_msix_map_base, nullptr)),
      m_msix_table(std::exchange(other.m_msix_table, nullptr)),
      m_msix_table_size(std::exchange(other.m_msix_table_size, 0)) {}

DeviceIrq& DeviceIrq::operator=(DeviceIrq&& other) noexcept {
  if (this != &other) {
    cleanup_msix_mapping();

    for (const VectorEntry& e : m_vectors.view()) {
      (void)sys::cap::revoke(sys::NULL_CAP, e.root_irq);
      (void)sys::cap::remove(sys::NULL_CAP, e.root_irq);
    }

    m_mode = std::exchange(other.m_mode, IrqMode::None);
    m_vectors = std::move(other.m_vectors);
    m_msi_count = std::exchange(other.m_msi_count, 0);
    m_msi_mask = std::exchange(other.m_msi_mask, 0);
    m_msix_mmio = std::exchange(other.m_msix_mmio, sys::NULL_CAP);
    m_msix_map_base = std::exchange(other.m_msix_map_base, nullptr);
    m_msix_table = std::exchange(other.m_msix_table, nullptr);
    m_msix_table_size = std::exchange(other.m_msix_table_size, 0);
  }

  return *this;
}

DeviceIrq::~DeviceIrq() noexcept {
  cleanup_msix_mapping();

  for (const VectorEntry& e : m_vectors.view()) {
    (void)sys::cap::revoke(sys::NULL_CAP, e.root_irq);
    (void)sys::cap::remove(sys::NULL_CAP, e.root_irq);
  }
}

void DeviceIrq::cleanup_msix_mapping() noexcept {
  if (m_msix_map_base != nullptr) {
    (void)sys::mem::unmap(m_msix_map_base);
    m_msix_map_base = nullptr;
    m_msix_table = nullptr;
    m_msix_table_size = 0;
  }

  if (!m_msix_mmio.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_msix_mmio);
    m_msix_mmio = sys::NULL_CAP;
  }
}

DeviceIrq::VectorEntry* DeviceIrq::find_vector(std::uint16_t index) noexcept {
  for (VectorEntry& e : m_vectors.view()) {
    if (e.index == index) {
      return &e;
    }
  }

  return nullptr;
}

void DeviceIrq::write_msix_entry(std::uint16_t index, std::uint64_t addr, std::uint32_t data,
                                 bool masked) const noexcept {
  auto* entry = reinterpret_cast<volatile MsixTableEntry*>(m_msix_table +
                                                           std::size_t{index} * MSIX_ENTRY_STRIDE);

  // Mask while updating address and data so a half-written vector can never fire, preserving
  // RsvdP bits [31:1] per PCIe Base Spec.
  const std::uint32_t ctrl = entry->vector_ctrl;
  entry->vector_ctrl = ctrl | MSIX_VECTOR_MASKED;
  std::atomic_thread_fence(std::memory_order_seq_cst);

  entry->addr_lo = static_cast<std::uint32_t>(addr & 0xFFFFFFFF);
  entry->addr_hi = static_cast<std::uint32_t>(addr >> 32);
  entry->data = data;
  std::atomic_thread_fence(std::memory_order_seq_cst);

  entry->vector_ctrl = masked ? (ctrl | MSIX_VECTOR_MASKED) : (ctrl & ~MSIX_VECTOR_MASKED);
  (void)entry->vector_ctrl;  // Read back to flush posted PCIe write.
}

void DeviceIrq::write_msix_mask(std::uint16_t index, bool masked) const noexcept {
  auto* entry = reinterpret_cast<volatile MsixTableEntry*>(m_msix_table +
                                                           std::size_t{index} * MSIX_ENTRY_STRIDE);
  const std::uint32_t ctrl = entry->vector_ctrl;
  entry->vector_ctrl = masked ? (ctrl | MSIX_VECTOR_MASKED) : (ctrl & ~MSIX_VECTOR_MASKED);
  (void)entry->vector_ctrl;
}

sys::Result<void> DeviceIrq::init_msix_table(const EcamSpace& ecam, Bdf bdf,
                                             sys::CapId device_memory, const BarSet& bars,
                                             const MsixCap& msix) noexcept {
  if (m_msix_table != nullptr) {
    return {};
  }

  if (device_memory.is_null() || msix.table_bir >= MAX_BARS) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const BarInfo& bar = bars.bars[msix.table_bir];
  const std::uint32_t tbl_bytes = msix.table_bytes();
  if (!bar.present || bar.is_io || bar.base == 0 || msix.table_offset > bar.size ||
      tbl_bytes > bar.size - msix.table_offset) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint64_t tbl_phys = bar.base + msix.table_offset;
  const std::uint64_t page_base = ulib::maths::align_down(tbl_phys, PAGE_SIZE);
  const std::uint64_t page_off = tbl_phys - page_base;
  const auto map_bytes = ulib::maths::align_up_checked(page_off + tbl_bytes, PAGE_SIZE);
  if (!map_bytes) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  auto mmio =
      sys::dev::memory_create(device_memory, page_base, *map_bytes, sys::CacheMode::Uncacheable);
  if (!mmio) [[unlikely]] {
    return std::unexpected(mmio.error());
  }

  const auto mapped = sys::dev::mmio_map(*mmio);
  if (!mapped) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *mmio);
    return std::unexpected(mapped.error());
  }

  // Ensure MemorySpace decode is on (for MSI-X table MMIO) and legacy INTx is disabled.
  const auto res = ecam.modify<std::uint16_t>(bdf, reg::COMMAND, [](const std::uint16_t raw) {
    return CommandReg{raw}.with_memory_space().with_interrupt_disable().raw();
  });
  if (!res) [[unlikely]] {
    (void)sys::mem::unmap(*mapped);
    (void)sys::cap::remove(sys::NULL_CAP, *mmio);
    return res;
  }

  m_msix_mmio = *mmio;
  m_msix_map_base = *mapped;
  m_msix_table = static_cast<volatile std::byte*>(*mapped) + page_off;
  m_msix_table_size = msix.table_size;

  // Enable MSI-X with FunctionMask set, mask all table entries, then clear FunctionMask.
  const std::uint16_t ctrl_reg = msix.offset + MSIX_CTRL_OFFSET;
  (void)ecam.modify<std::uint16_t>(bdf, ctrl_reg, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v | MSIX_CTRL_ENABLE | MSIX_CTRL_FUNCTION_MASK);
  });

  for (std::uint16_t i = 0; i < m_msix_table_size; ++i) {
    write_msix_mask(i, true);
  }

  (void)ecam.modify<std::uint16_t>(bdf, ctrl_reg, [](std::uint16_t v) {
    return static_cast<std::uint16_t>((v | MSIX_CTRL_ENABLE) & ~MSIX_CTRL_FUNCTION_MASK);
  });

  return {};
}

sys::Result<sys::CapId> DeviceIrq::alloc_msix(const EcamSpace& ecam, Bdf bdf,
                                              sys::CapId irq_control, sys::CapId device_memory,
                                              const BarSet& bars, const DeviceCapabilities& caps,
                                              std::uint16_t vector_index,
                                              std::uint32_t target_cpu) noexcept {
  if (irq_control.is_null() || !caps.msix.present()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  if (m_mode != IrqMode::None && m_mode != IrqMode::Msix) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (vector_index >= caps.msix.table_size) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  if (find_vector(vector_index) != nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  disable_msi_hw(ecam, bdf, caps.msi);
  const bool initialized_table_here = (m_msix_table == nullptr);
  auto init = init_msix_table(ecam, bdf, device_memory, bars, caps.msix);
  if (!init) [[unlikely]] {
    return std::unexpected(init.error());
  }

  const auto rollback_fresh_msix = [&]() noexcept {
    if (initialized_table_here && m_mode == IrqMode::None) {
      disable_msix_hw(ecam, bdf, caps.msix);
      cleanup_msix_mapping();
    }
  };

  const auto msi = sys::dev::irq_create_msi(irq_control, bdf.packed(), target_cpu, 1);
  if (!msi) [[unlikely]] {
    rollback_fresh_msix();
    return std::unexpected(msi.error());
  }

  const auto driver_irq = mint_driver_irq(msi->irq);
  if (!driver_irq) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, msi->irq);
    rollback_fresh_msix();
    return std::unexpected(driver_irq.error());
  }

  const VectorEntry entry{.index = vector_index, .root_irq = msi->irq, .masked = false};
  if (!m_vectors.push_back(entry)) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *driver_irq);
    (void)sys::cap::remove(sys::NULL_CAP, msi->irq);
    rollback_fresh_msix();
    return std::unexpected(sys::Error::OutOfMemory);
  }

  write_msix_entry(vector_index, msi->address, msi->data, false);
  m_mode = IrqMode::Msix;
  return *driver_irq;
}

sys::Result<void> DeviceIrq::program_msi_config(const EcamSpace& ecam, Bdf bdf, const MsiCap& msi,
                                                std::uint64_t addr, std::uint32_t data,
                                                std::uint8_t mme_log2,
                                                std::uint32_t mask_bits) noexcept {
  const std::uint16_t ctrl_reg = msi.offset + MSI_CTRL_OFFSET;

  // Disable MSI while rewriting address/data registers.
  (void)ecam.modify<std::uint16_t>(bdf, ctrl_reg, [](std::uint16_t v) {
    return static_cast<std::uint16_t>(v & ~MSI_CTRL_ENABLE);
  });

  auto res = ecam.write<std::uint32_t>(bdf, msi.offset + MSI_ADDR_LO_OFFSET,
                                       static_cast<std::uint32_t>(addr & 0xFFFFFFFF));
  if (!res) [[unlikely]] {
    return res;
  }

  if (msi.is_64bit) {
    (void)ecam.write<std::uint32_t>(bdf, msi.offset + MSI_ADDR_HI_OFFSET,
                                    static_cast<std::uint32_t>(addr >> 32));
    (void)ecam.write<std::uint16_t>(bdf, msi.offset + MSI_DATA_64_OFFSET,
                                    static_cast<std::uint16_t>(data & 0xFFFF));

    if (msi.per_vector_masking) {
      (void)ecam.write<std::uint32_t>(
          bdf, static_cast<std::uint16_t>(msi.offset + MSI_MASK_64_OFFSET), mask_bits);
    }
  } else {
    (void)ecam.write<std::uint16_t>(bdf, msi.offset + MSI_DATA_32_OFFSET,
                                    static_cast<std::uint16_t>(data & 0xFFFF));

    if (msi.per_vector_masking) {
      (void)ecam.write<std::uint32_t>(bdf, msi.offset + MSI_MASK_32_OFFSET, mask_bits);
    }
  }

  return ecam.modify<std::uint16_t>(bdf, ctrl_reg, [mme_log2](std::uint16_t v) {
    return static_cast<std::uint16_t>((v & ~MSI_CTRL_MME_MASK) |
                                      ((std::uint16_t{mme_log2} & 0x7u) << 4) | MSI_CTRL_ENABLE);
  });
}

sys::Result<sys::CapId> DeviceIrq::alloc_msi(const EcamSpace& ecam, Bdf bdf, sys::CapId irq_control,
                                             const DeviceCapabilities& caps,
                                             std::uint32_t target_cpu,
                                             std::uint32_t count) noexcept {
  if (irq_control.is_null() || !caps.msi.present()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  if (m_mode != IrqMode::None) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (count == 0 || !ulib::maths::is_pow2(count) || count > caps.msi.max_vectors) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  disable_msix_hw(ecam, bdf, caps.msix);
  (void)ecam.modify<std::uint16_t>(bdf, reg::COMMAND, [](std::uint16_t raw) {
    return CommandReg{raw}.with_interrupt_disable().raw();
  });

  auto msi = sys::dev::irq_create_msi(irq_control, bdf.packed(), target_cpu, count);
  if (!msi) [[unlikely]] {
    return std::unexpected(msi.error());
  }

  auto driver_irq = mint_driver_irq(msi->irq);
  if (!driver_irq) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, msi->irq);
    return std::unexpected(driver_irq.error());
  }

  const VectorEntry entry{.index = 0, .root_irq = msi->irq};
  if (!m_vectors.push_back(entry)) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *driver_irq);
    (void)sys::cap::remove(sys::NULL_CAP, msi->irq);
    return std::unexpected(sys::Error::OutOfMemory);
  }

  const auto mme_log2 = static_cast<std::uint8_t>(ulib::maths::log2(count));
  auto res = program_msi_config(ecam, bdf, caps.msi, msi->address, msi->data, mme_log2, 0);
  if (!res) [[unlikely]] {
    m_vectors.pop_back();
    (void)sys::cap::remove(sys::NULL_CAP, *driver_irq);
    (void)sys::cap::remove(sys::NULL_CAP, msi->irq);
    return std::unexpected(res.error());
  }

  m_msi_count = count;
  m_msi_mask = 0;
  m_mode = IrqMode::Msi;
  return *driver_irq;
}

sys::Result<sys::CapId> DeviceIrq::alloc_gsi(const EcamSpace& ecam, Bdf bdf, sys::CapId irq_control,
                                             const DeviceCapabilities& caps, std::uint32_t gsi,
                                             std::uint32_t target_cpu,
                                             sys::GsiFlags flags) noexcept {
  if (irq_control.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  if (m_mode != IrqMode::None) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  disable_msix_hw(ecam, bdf, caps.msix);
  disable_msi_hw(ecam, bdf, caps.msi);

  auto irq = sys::dev::irq_create_gsi(irq_control, gsi, target_cpu, flags);
  if (!irq) [[unlikely]] {
    return std::unexpected(irq.error());
  }

  auto driver_irq = mint_driver_irq(*irq);
  if (!driver_irq) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *irq);
    return std::unexpected(driver_irq.error());
  }

  const VectorEntry entry{.index = 0, .root_irq = *irq};
  if (!m_vectors.push_back(entry)) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *driver_irq);
    (void)sys::cap::remove(sys::NULL_CAP, *irq);
    return std::unexpected(sys::Error::OutOfMemory);
  }

  (void)ecam.modify<std::uint16_t>(bdf, reg::COMMAND, [](std::uint16_t raw) {
    return CommandReg{raw}.without_interrupt_disable().raw();
  });

  m_mode = IrqMode::Gsi;
  return *driver_irq;
}

sys::Result<void> DeviceIrq::move_vector(const EcamSpace& ecam, Bdf bdf,
                                         const DeviceCapabilities& caps, std::uint16_t vector_index,
                                         std::uint32_t new_cpu) noexcept {
  if (m_mode != IrqMode::Msix && m_mode != IrqMode::Msi) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  const VectorEntry* entry = find_vector(vector_index);
  if (entry == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  // Ask kernel to allocate the new vector on `new_cpu` while keeping the old one live.
  const auto moved = sys::dev::irq_move(entry->root_irq, new_cpu);
  if (!moved) [[unlikely]] {
    return std::unexpected(moved.error());
  }

  // Reprogram hardware to target the new (address, data) and flush posted writes.
  if (m_mode == IrqMode::Msix) {
    write_msix_entry(vector_index, moved->address, moved->data, entry->masked);
  } else {
    const auto ctrl = ecam.read<std::uint16_t>(bdf, caps.msi.offset + MSI_CTRL_OFFSET);
    if (!ctrl) [[unlikely]] {
      return std::unexpected(ctrl.error());
    }

    const auto mme_log2 = static_cast<std::uint8_t>((*ctrl >> 4) & 0x7);
    auto prog =
        program_msi_config(ecam, bdf, caps.msi, moved->address, moved->data, mme_log2, m_msi_mask);
    if (!prog) [[unlikely]] {
      return prog;
    }
  }

  // Tell kernel the device now targets the new vector so the old vector can be retired.
  return sys::dev::irq_move_done(entry->root_irq);
}

sys::Result<void> DeviceIrq::set_masked(const EcamSpace& ecam, Bdf bdf,
                                        const DeviceCapabilities& caps, std::uint16_t vector_index,
                                        bool masked) noexcept {
  if (m_mode == IrqMode::Msix) {
    VectorEntry* const entry = find_vector(vector_index);
    if (entry == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    write_msix_mask(vector_index, masked);
    entry->masked = masked;
    return {};
  }

  if (m_mode == IrqMode::Msi && caps.msi.per_vector_masking) {
    if (vector_index >= m_msi_count || find_vector(0) == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    const std::uint16_t off = caps.msi.is_64bit ? MSI_MASK_64_OFFSET : MSI_MASK_32_OFFSET;
    const std::uint16_t mask_reg = caps.msi.offset + off;
    const std::uint32_t bit = 1u << vector_index;

    auto res = ecam.modify<std::uint32_t>(
        bdf, mask_reg, [bit, masked](std::uint32_t v) { return masked ? (v | bit) : (v & ~bit); });
    if (res) {
      if (masked) {
        m_msi_mask |= bit;
      } else {
        m_msi_mask &= ~bit;
      }
    }

    return res;
  }

  if (m_mode == IrqMode::Gsi) {
    VectorEntry* const entry = find_vector(0);
    if (vector_index != 0 || entry == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    const auto res = ecam.modify<std::uint16_t>(bdf, reg::COMMAND, [masked](std::uint16_t raw) {
      const CommandReg cmd{raw};
      return masked ? cmd.with_interrupt_disable().raw() : cmd.without_interrupt_disable().raw();
    });
    if (res) {
      entry->masked = masked;
    }

    return res;
  }

  return std::unexpected(sys::Error::NotImplemented);
}

void DeviceIrq::release_all(const EcamSpace& ecam, Bdf bdf,
                            const DeviceCapabilities& caps) noexcept {
  if (m_mode == IrqMode::Msix && m_msix_table != nullptr) {
    for (std::uint16_t i = 0; i < m_msix_table_size; ++i) {
      write_msix_mask(i, true);
    }

    disable_msix_hw(ecam, bdf, caps.msix);
  } else if (m_mode == IrqMode::Msi) {
    disable_msi_hw(ecam, bdf, caps.msi);
  }

  (void)ecam.modify<std::uint16_t>(bdf, reg::COMMAND, [](std::uint16_t raw) {
    return CommandReg{raw}.with_interrupt_disable().raw();
  });

  cleanup_msix_mapping();

  for (const VectorEntry& e : m_vectors.view()) {
    (void)sys::cap::revoke(sys::NULL_CAP, e.root_irq);
    (void)sys::cap::remove(sys::NULL_CAP, e.root_irq);
  }

  m_vectors.clear();
  m_msi_count = 0;
  m_msi_mask = 0;
  m_mode = IrqMode::None;
}
}  // namespace user::pci