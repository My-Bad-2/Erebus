#pragma once

#include <array>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "blk_server/backend.hpp"
#include "dma/dma.hpp"
#include "nvme/regs.hpp"
#include "rt/pci.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::nvme {
struct NamespaceInfo {
  std::uint32_t nsid{0};
  rt::blk::DeviceInfo dev_info{};
  std::array<char, 41> model{};
  VsReg version{};
  std::size_t max_transfer_bytes{0};

  [[nodiscard]] constexpr std::string_view model_view() const noexcept {
    std::size_t len = 0;
    while (len < model.size() - 1 && model[len] != '\0') {
      ++len;
    }

    return {model.data(), len};
  }
};

class NvmeController {
  static constexpr std::uint16_t ADMIN_Q_DEPTH = 32;
  static constexpr std::uint16_t IO_Q_DEPTH = 64;
  static constexpr std::size_t BOUNCE_BYTES = 256 * 1024;  // 64 pages max per command
  static constexpr std::size_t BOUNCE_PAGES = BOUNCE_BYTES / sys::PAGE_SIZE;
  static constexpr std::size_t DMA_POOL_QUOTA = 1024 * 1024;
  static constexpr std::size_t MAX_NAMESPACES = 16;
  static constexpr std::size_t ZC_MAX_BYTES = MAX_PRP_PAGES * sys::PAGE_SIZE;  // 2 MiB (512 PRPs)

  static_assert(ADMIN_Q_DEPTH * sizeof(SqEntry) <= sys::PAGE_SIZE);
  static_assert(IO_Q_DEPTH * sizeof(SqEntry) <= sys::PAGE_SIZE);
  static_assert(BOUNCE_PAGES <= MAX_PRP_PAGES);

  struct QueuePair {
    dma::DmaBuffer sq_buf{};
    dma::DmaBuffer cq_buf{};
    std::uint16_t qid{0};
    std::uint16_t depth{0};
    std::uint16_t sq_tail{0};
    std::uint16_t cq_head{0};
    std::uint16_t next_cid{1};
    std::uint8_t phase{1};
  };

  rt::pci::DeviceHandle m_dev{};
  dma::DmaContext m_dma{};
  dma::MmioWindow m_regs{};

  QueuePair m_admin{};
  QueuePair m_io{};

  dma::DmaBuffer m_prp_buf{};
  dma::DmaBuffer m_zc_prp_buf{};
  dma::DmaBuffer m_bounce_buf{};

  std::uint64_t m_bounce_prp1{0};
  std::uint64_t m_bounce_prp2_direct{0};
  std::size_t m_max_transfer_bytes{BOUNCE_BYTES};
  std::size_t m_zc_max_transfer_bytes{ZC_MAX_BYTES};

  sys::CapId m_irq{sys::NULL_CAP};
  sys::CapId m_irq_notif{sys::NULL_CAP};
  std::uint16_t m_io_iv{0};
  bool m_irq_is_level{false};
  bool m_irq_is_msix{false};

  std::size_t m_doorbell_stride{0};
  std::uint64_t m_timeout_ns{5'000'000'000};  // 5 seconds
  bool m_supports_flush{false};
  bool m_supports_dsm{false};
  VsReg m_version{};
  std::array<char, 41> m_model{};
  ulib::Vector<NamespaceInfo> m_namespaces{};

  NvmeController() noexcept = default;

  void release() noexcept;

  [[nodiscard]] std::uint32_t read32(std::size_t off) const noexcept {
    return m_regs.read<std::uint32_t>(off);
  }

  void write32(std::size_t off, std::uint32_t val) const noexcept {
    m_regs.write<std::uint32_t>(off, val);
  }

  [[nodiscard]] std::uint64_t read64(std::size_t off) const noexcept {
    return m_regs.read<std::uint64_t>(off);
  }

  void write64(std::size_t off, std::uint64_t val) const noexcept {
    m_regs.write<std::uint64_t>(off, val);
  }

  [[nodiscard]] std::size_t sq_doorbell_off(std::uint16_t qid) const noexcept {
    return reg::DBL_BASE + static_cast<std::size_t>(2u * qid) * m_doorbell_stride;
  }

  [[nodiscard]] std::size_t cq_doorbell_off(std::uint16_t qid) const noexcept {
    return reg::DBL_BASE + static_cast<std::size_t>(2u * qid + 1u) * m_doorbell_stride;
  }

  [[nodiscard]] const NamespaceInfo* find_namespace(std::uint32_t nsid) const noexcept;
  [[nodiscard]] sys::Result<void> wait_ready(bool expected_ready) const noexcept;
  [[nodiscard]] sys::Result<std::uint32_t> submit_sync(QueuePair& qp, SqEntry& cmd,
                                                       bool use_irq) noexcept;
  void set_bounce_prps(SqEntry& cmd, std::size_t byte_len) const noexcept;
  [[nodiscard]] sys::Result<void> probe_namespaces(std::uint32_t ctrl_index,
                                                   std::uint8_t mpsmin) noexcept;

  [[nodiscard]] sys::Result<void> execute_zero_copy(std::uint32_t nsid, std::uint64_t start_lba,
                                                    std::uint32_t block_count,
                                                    std::uint32_t block_size, bool is_write,
                                                    bool fua, bool use_irq,
                                                    const blk_server::IoRequest& req) noexcept;

 public:
  NvmeController(const NvmeController&) = delete;
  NvmeController& operator=(const NvmeController&) = delete;
  NvmeController(NvmeController&& other) noexcept;
  NvmeController& operator=(NvmeController&& other) noexcept;
  ~NvmeController() noexcept;

  [[nodiscard]] static sys::Result<NvmeController> create(rt::pci::DeviceHandle dev,
                                                          const rt::pci::DeviceInfo& pci_info,
                                                          std::uint32_t ctrl_index) noexcept;

  [[nodiscard]] std::span<const NamespaceInfo> namespaces() const noexcept {
    return {m_namespaces.data(), m_namespaces.size()};
  }

  [[nodiscard]] sys::Result<std::uint32_t> execute_io(std::uint32_t nsid,
                                                      const blk_server::IoRequest& req) noexcept;
};

class NvmeNamespaceBackend final : public blk_server::BlockBackend {
  NvmeController* m_ctrl{nullptr};
  std::uint32_t m_nsid{0};
  rt::blk::DeviceInfo m_info{};

 public:
  NvmeNamespaceBackend(NvmeController* ctrl, const NamespaceInfo& ns) noexcept
      : m_ctrl(ctrl), m_nsid(ns.nsid), m_info(ns.dev_info) {}

  [[nodiscard]] rt::blk::DeviceInfo info() const noexcept override { return m_info; }

  [[nodiscard]] sys::Result<std::uint32_t> execute(
      const blk_server::IoRequest& req) noexcept override {
    return m_ctrl->execute_io(m_nsid, req);
  }
};
}  // namespace user::nvme
