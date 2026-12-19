#pragma once

#include <array>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "ahci/regs.hpp"
#include "blk_server/backend.hpp"
#include "dma/dma.hpp"
#include "rt/pci.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::ahci {
struct PortInfo {
  std::uint32_t port_index{0};
  rt::blk::DeviceInfo dev_info{};
  std::array<char, 41> model{};
  std::uint8_t link_speed{0};
  bool lba48{false};
  std::uint8_t ncq_depth{1};

  [[nodiscard]] constexpr std::string_view model_view() const noexcept {
    std::size_t len = 0;
    while (len < model.size() - 1 && model[len] != '\0') {
      ++len;
    }

    return {model.data(), len};
  }
};

class AhciController {
  static constexpr std::size_t MAX_PORTS = 32;
  static constexpr std::size_t BOUNCE_BYTES = 256 * 1024;  // 64 pages max per command
  static constexpr std::size_t MAX_PRDT = 64;
  static constexpr std::size_t DMA_POOL_QUOTA = 1024 * 1024;

  struct ActivePort {
    std::uint32_t index{0};
    dma::DmaBuffer meta_buf{};  // 1 page: CLB + FB + CTBA[0] (header + 64 PRDT entries)
    bool lba48{false};
    bool supports_flush{false};
    bool supports_flush_ext{false};
    bool supports_trim{false};
    std::uint16_t max_dsm_blocks{1};
    std::uint8_t ncq_depth{1};
    std::uint8_t link_speed{0};
    rt::blk::DeviceInfo dev_info{};
  };

  rt::pci::DeviceHandle m_dev{};
  dma::DmaContext m_dma{};
  dma::MmioWindow m_abar{};
  dma::DmaBuffer m_bounce_buf{};

  sys::CapId m_irq{sys::NULL_CAP};
  sys::CapId m_irq_notif{sys::NULL_CAP};
  bool m_irq_is_level{false};
  bool m_s64a{false};
  bool m_sss{false};
  std::uint8_t m_cmd_slots{1};

  std::array<std::int8_t, MAX_PORTS> m_port_slot{};
  ulib::Vector<ActivePort> m_ports{};
  ulib::Vector<PortInfo> m_port_infos{};

  AhciController() noexcept { m_port_slot.fill(-1); }

  void release() noexcept;

  [[nodiscard]] static constexpr std::size_t port_off(std::uint32_t port,
                                                      std::size_t reg) noexcept {
    return hba_reg::PORT_BASE + static_cast<std::size_t>(port) * hba_reg::PORT_STRIDE + reg;
  }

  [[nodiscard]] std::uint32_t read_hba_raw(std::size_t reg) const noexcept {
    return m_abar.read<std::uint32_t>(reg);
  }

  void write_hba_raw(std::size_t reg, std::uint32_t value) const noexcept {
    m_abar.write<std::uint32_t>(reg, value);
  }

  [[nodiscard]] std::uint32_t read_port_raw(std::uint32_t port, std::size_t reg) const noexcept {
    return m_abar.read<std::uint32_t>(port_off(port, reg));
  }

  void write_port_raw(std::uint32_t port, std::size_t reg, std::uint32_t value) const noexcept {
    m_abar.write<std::uint32_t>(port_off(port, reg), value);
  }

  [[nodiscard]] ActivePort* find_port(std::uint32_t port_index) noexcept;
  [[nodiscard]] sys::Result<void> bios_handoff() noexcept;
  [[nodiscard]] sys::Result<void> stop_port(std::uint32_t port) noexcept;
  [[nodiscard]] sys::Result<void> start_port(std::uint32_t port) noexcept;
  [[nodiscard]] sys::Result<void> wait_port_ready(std::uint32_t port) const noexcept;
  void quiesce_port(std::uint32_t port) noexcept;
  [[nodiscard]] sys::Result<void> comreset_port(std::uint32_t port) noexcept;
  void recover_port(ActivePort& port, bool hard_reset) noexcept;

  [[nodiscard]] sys::Result<void> issue_slot0(ActivePort& port, const FisRegH2D& fis, bool is_write,
                                              std::span<const sys::DmaSegment> segs,
                                              std::size_t byte_len, bool use_irq) noexcept;
  [[nodiscard]] sys::Result<void> probe_port(std::uint32_t port,
                                             std::uint32_t& disk_counter) noexcept;

 public:
  AhciController(const AhciController&) = delete;
  AhciController& operator=(const AhciController&) = delete;
  AhciController(AhciController&& other) noexcept;
  AhciController& operator=(AhciController&& other) noexcept;
  ~AhciController() noexcept;

  [[nodiscard]] static sys::Result<AhciController> create(rt::pci::DeviceHandle dev,
                                                          const rt::pci::DeviceInfo& pci_info,
                                                          std::uint32_t& disk_counter) noexcept;

  [[nodiscard]] std::span<const PortInfo> ports() const noexcept {
    return {m_port_infos.data(), m_port_infos.size()};
  }

  [[nodiscard]] sys::Result<std::uint32_t> execute_io(std::uint32_t port_index,
                                                      const blk_server::IoRequest& req) noexcept;
};

class AhciPortBackend final : public blk_server::BlockBackend {
  AhciController* m_ctrl{nullptr};
  std::uint32_t m_port_index{0};
  rt::blk::DeviceInfo m_info{};

 public:
  AhciPortBackend(AhciController* ctrl, const PortInfo& p) noexcept
      : m_ctrl(ctrl), m_port_index(p.port_index), m_info(p.dev_info) {}

  [[nodiscard]] rt::blk::DeviceInfo info() const noexcept override { return m_info; }

  [[nodiscard]] sys::Result<std::uint32_t> execute(
      const blk_server::IoRequest& req) noexcept override {
    return m_ctrl->execute_io(m_port_index, req);
  }
};
}  // namespace user::ahci
