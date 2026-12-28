module;

#include <macros/bitfield.hpp>

export module erebus.svc.nvme;

export import erebus.api;
export import erebus.base;
export import erebus.blk_server;
export import erebus.containers;
export import erebus.dma;
import erebus.libc;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::nvme {
inline constexpr std::uint8_t PCI_CLASS_STORAGE = erebus::pci::CLASS_STORAGE;
inline constexpr std::uint8_t PCI_SUBCLASS_NVME = erebus::pci::SUBCLASS_NVME;
inline constexpr std::uint8_t PCI_PROGIF_NVME = erebus::pci::PROGIF_NVME;

// BAR0 Controller Registers (NVMe Base Spec §3.1).
namespace reg {
inline constexpr std::size_t CAP = 0x00;    // 64-bit Controller Capabilities
inline constexpr std::size_t VS = 0x08;     // 32-bit Version
inline constexpr std::size_t INTMS = 0x0C;  // 32-bit Interrupt Mask Set
inline constexpr std::size_t INTMC = 0x10;  // 32-bit Interrupt Mask Clear
inline constexpr std::size_t CC = 0x14;     // 32-bit Controller Configuration
inline constexpr std::size_t CSTS = 0x1C;   // 32-bit Controller Status
inline constexpr std::size_t NSSR = 0x20;   // 32-bit NVM Subsystem Reset (Optional)
inline constexpr std::size_t AQA = 0x24;    // 32-bit Admin Queue Attributes
inline constexpr std::size_t ASQ = 0x28;    // 64-bit Admin SQ Base Address
inline constexpr std::size_t ACQ = 0x30;    // 64-bit Admin CQ Base Address
inline constexpr std::size_t DBL_BASE = 0x1000;
}  // namespace reg

class CapReg {
  std::uint64_t m_data{0};

 public:
  constexpr explicit CapReg(std::uint64_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RO(std::uint16_t, mqes, 0, 16)
  BF_BIT_RO(cqr, 16)
  BF_RO(std::uint8_t, ams, 17, 2)
  BF_RO(std::uint8_t, to, 24, 8)
  BF_RO(std::uint8_t, dstrd, 32, 4)
  BF_BIT_RO(nssrs, 36)
  BF_BIT_RO(css_nvm, 37)
  BF_RO(std::uint8_t, mpsmin, 48, 4)
  BF_RO(std::uint8_t, mpsmax, 52, 4)

  [[nodiscard]] constexpr std::uint32_t max_queue_entries() const noexcept {
    return static_cast<std::uint32_t>(get_mqes()) + 1u;
  }

  [[nodiscard]] constexpr std::size_t doorbell_stride() const noexcept {
    return std::size_t{4} << get_dstrd();
  }

  [[nodiscard]] constexpr std::uint64_t timeout_ns() const noexcept {
    std::uint64_t units = std::clamp<std::uint64_t>(get_to(), 4, 60);
    return units * 500'000'000ull;
  }

  [[nodiscard]] constexpr std::size_t min_page_size() const noexcept {
    return std::size_t{4096} << get_mpsmin();
  }
};

class VsReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit VsReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RO(std::uint8_t, ter, 0, 8)
  BF_RO(std::uint8_t, mnr, 8, 8)
  BF_RO(std::uint16_t, mjr, 16, 16)
};

inline constexpr std::uint8_t CC_SHN_NONE = 0;
inline constexpr std::uint8_t CC_SHN_NORMAL = 1;
inline constexpr std::uint8_t CC_SHN_ABRUPT = 2;

class CcReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit CcReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RW(en, 0)
  BF_RW(std::uint8_t, css, 4, 3)
  BF_RW(std::uint8_t, mps, 7, 4)
  BF_RW(std::uint8_t, ams, 11, 3)
  BF_RW(std::uint8_t, shn, 14, 2)
  BF_RW(std::uint8_t, iosqes, 16, 4)
  BF_RW(std::uint8_t, iocqes, 20, 4)
};

inline constexpr std::uint8_t CSTS_SHST_NORMAL = 0;
inline constexpr std::uint8_t CSTS_SHST_OCCURRING = 1;
inline constexpr std::uint8_t CSTS_SHST_COMPLETE = 2;

class CstsReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit CstsReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RO(rdy, 0)
  BF_BIT_RO(cfs, 1)
  BF_RO(std::uint8_t, shst, 2, 2)
  BF_BIT_RO(nssro, 4)
};

class AqaReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit AqaReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint16_t, asqs, 0, 12)
  BF_RW(std::uint16_t, acqs, 16, 12)
};

// Admin Command Opcodes.
inline constexpr std::uint8_t ADMIN_DELETE_IO_SQ = 0x00;
inline constexpr std::uint8_t ADMIN_CREATE_IO_SQ = 0x01;
inline constexpr std::uint8_t ADMIN_DELETE_IO_CQ = 0x04;
inline constexpr std::uint8_t ADMIN_CREATE_IO_CQ = 0x05;
inline constexpr std::uint8_t ADMIN_IDENTIFY = 0x06;
inline constexpr std::uint8_t ADMIN_SET_FEATURES = 0x09;

// Identify CNS values.
inline constexpr std::uint32_t CNS_NAMESPACE = 0x00;
inline constexpr std::uint32_t CNS_CONTROLLER = 0x01;
inline constexpr std::uint32_t CNS_ACTIVE_NS_LIST = 0x02;

// Feature IDs.
inline constexpr std::uint32_t FID_NUM_QUEUES = 0x07;

// NVM Command Set Opcodes.
inline constexpr std::uint8_t NVM_FLUSH = 0x00;
inline constexpr std::uint8_t NVM_WRITE = 0x01;
inline constexpr std::uint8_t NVM_READ = 0x02;
inline constexpr std::uint8_t NVM_WRITE_ZEROES = 0x08;
inline constexpr std::uint8_t NVM_DSM = 0x09;

// Identify Controller CTRATT / OACS / ONCS bits & Dataset Management attributes.
inline constexpr std::uint32_t CTRATT_FDP = 1u << 19;
inline constexpr std::uint16_t OACS_DIRECTIVES = 1u << 5;
inline constexpr std::uint16_t ONCS_DSM = 1u << 2;
inline constexpr std::uint16_t ONCS_WRITE_ZEROES = 1u << 3;
inline constexpr std::uint32_t DSM_ATTR_DEALLOCATE = 1u << 2;

inline constexpr std::uint32_t MAX_NLB_PER_CMD = 65536u;
inline constexpr std::size_t PRP_ENTRIES_PER_PAGE = 512u;
inline constexpr std::size_t MAX_PRP_PAGES = 1u + PRP_ENTRIES_PER_PAGE;

struct alignas(16) DsmRange {
  std::uint32_t context_attrs{0};
  std::uint32_t nlb{0};
  std::uint64_t slba{0};
};
static_assert(sizeof(DsmRange) == 16);

struct alignas(64) SqEntry {
  std::uint8_t opcode{0};
  std::uint8_t flags{0};
  std::uint16_t cid{0};
  std::uint32_t nsid{0};
  std::uint64_t reserved{0};
  std::uint64_t mptr{0};
  std::uint64_t prp1{0};
  std::uint64_t prp2{0};
  std::uint32_t cdw10{0};
  std::uint32_t cdw11{0};
  std::uint32_t cdw12{0};
  std::uint32_t cdw13{0};
  std::uint32_t cdw14{0};
  std::uint32_t cdw15{0};

  [[nodiscard]] static constexpr SqEntry identify_controller(std::uint64_t prp1) noexcept {
    return SqEntry{
        .opcode = ADMIN_IDENTIFY,
        .nsid = 0,
        .prp1 = prp1,
        .cdw10 = CNS_CONTROLLER,
    };
  }

  [[nodiscard]] static constexpr SqEntry identify_active_ns_list(
      std::uint64_t prp1, std::uint32_t start_nsid = 0) noexcept {
    return SqEntry{
        .opcode = ADMIN_IDENTIFY,
        .nsid = start_nsid,
        .prp1 = prp1,
        .cdw10 = CNS_ACTIVE_NS_LIST,
    };
  }

  [[nodiscard]] static constexpr SqEntry identify_namespace(std::uint32_t nsid,
                                                            std::uint64_t prp1) noexcept {
    return SqEntry{
        .opcode = ADMIN_IDENTIFY,
        .nsid = nsid,
        .prp1 = prp1,
        .cdw10 = CNS_NAMESPACE,
    };
  }

  [[nodiscard]] static constexpr SqEntry set_num_queues(std::uint16_t sq_count,
                                                        std::uint16_t cq_count) noexcept {
    std::uint32_t sq0 = sq_count > 0 ? static_cast<std::uint32_t>(sq_count - 1u) : 0u;
    std::uint32_t cq0 = cq_count > 0 ? static_cast<std::uint32_t>(cq_count - 1u) : 0u;
    return SqEntry{
        .opcode = ADMIN_SET_FEATURES,
        .cdw10 = FID_NUM_QUEUES,
        .cdw11 = (cq0 << 16) | sq0,
    };
  }

  [[nodiscard]] static constexpr SqEntry create_io_cq(std::uint16_t qid, std::uint16_t depth,
                                                      std::uint64_t prp1, std::uint16_t iv,
                                                      bool ien) noexcept {
    return SqEntry{
        .opcode = ADMIN_CREATE_IO_CQ,
        .prp1 = prp1,
        .cdw10 = (static_cast<std::uint32_t>(depth - 1u) << 16) | qid,
        .cdw11 = (static_cast<std::uint32_t>(iv) << 16) | (ien ? (1u << 1) : 0u) | 1u,
    };
  }

  [[nodiscard]] static constexpr SqEntry create_io_sq(std::uint16_t qid, std::uint16_t depth,
                                                      std::uint64_t prp1,
                                                      std::uint16_t cqid) noexcept {
    return SqEntry{
        .opcode = ADMIN_CREATE_IO_SQ,
        .prp1 = prp1,
        .cdw10 = (static_cast<std::uint32_t>(depth - 1u) << 16) | qid,
        .cdw11 = (static_cast<std::uint32_t>(cqid) << 16) | 1u,
    };
  }

  [[nodiscard]] static constexpr SqEntry flush(std::uint32_t nsid) noexcept {
    return SqEntry{.opcode = NVM_FLUSH, .nsid = nsid};
  }

  static constexpr std::uint32_t NVM_RW_FUA = 1u << 30;
  static constexpr std::uint32_t NVM_WRITE_DTYPE_DATA_PLACEMENT = 2u << 20;

  [[nodiscard]] static constexpr SqEntry rw(bool is_write, std::uint32_t nsid, std::uint64_t lba,
                                            std::uint32_t block_count, std::uint64_t prp1,
                                            std::uint64_t prp2, bool fua = false,
                                            bool has_placement_hint = false,
                                            std::uint16_t placement_handle = 0) noexcept {
    bool use_fdp = is_write && has_placement_hint;
    return SqEntry{
        .opcode = is_write ? NVM_WRITE : NVM_READ,
        .nsid = nsid,
        .prp1 = prp1,
        .prp2 = prp2,
        .cdw10 = static_cast<std::uint32_t>(lba),
        .cdw11 = static_cast<std::uint32_t>(lba >> 32),
        .cdw12 = (block_count - 1u) | (fua ? NVM_RW_FUA : 0u) |
                 (use_fdp ? NVM_WRITE_DTYPE_DATA_PLACEMENT : 0u),
        .cdw13 = use_fdp ? (static_cast<std::uint32_t>(placement_handle) << 16) : 0u,
    };
  }

  [[nodiscard]] static constexpr SqEntry dsm_deallocate(std::uint32_t nsid, std::uint64_t prp1,
                                                        std::uint8_t num_ranges) noexcept {
    return SqEntry{
        .opcode = NVM_DSM,
        .nsid = nsid,
        .prp1 = prp1,
        .cdw10 = static_cast<std::uint32_t>(num_ranges - 1u),
        .cdw11 = DSM_ATTR_DEALLOCATE,
    };
  }
};
static_assert(sizeof(SqEntry) == 64);

struct alignas(16) CqEntry {
  std::uint32_t result{0};
  std::uint32_t reserved{0};
  std::uint16_t sq_head{0};
  std::uint16_t sq_id{0};
  std::uint16_t cid{0};
  std::uint16_t status{0};  // bit 0 = Phase Tag, bits [15:1] = Status Field

  [[nodiscard]] constexpr std::uint8_t phase() const noexcept {
    return static_cast<std::uint8_t>(status & 1u);
  }

  [[nodiscard]] constexpr std::uint16_t status_field() const noexcept {
    return static_cast<std::uint16_t>(status >> 1);
  }

  [[nodiscard]] constexpr std::uint8_t status_code() const noexcept {
    return static_cast<std::uint8_t>((status >> 1) & 0xFFu);
  }

  [[nodiscard]] constexpr std::uint8_t status_code_type() const noexcept {
    return static_cast<std::uint8_t>((status >> 9) & 0x7u);
  }

  [[nodiscard]] constexpr bool succeeded() const noexcept { return status_field() == 0; }
};
static_assert(sizeof(CqEntry) == 16);

struct IdentifyControllerInfo {
  std::uint32_t nn{0};
  std::uint8_t mdts{0};
  std::size_t max_transfer_bytes{0};  // 0 = unlimited
  bool supports_flush{false};
  bool supports_dsm{false};
  bool supports_write_zeroes{false};
  bool supports_fdp{false};
  std::array<char, 41> model{};

  [[nodiscard]] constexpr std::string_view model_view() const noexcept {
    std::size_t len = 0;
    while (len < model.size() - 1 && model[len] != '\0') {
      ++len;
    }

    return {model.data(), len};
  }
};

[[nodiscard]] constexpr IdentifyControllerInfo parse_identify_controller(
    std::span<const std::byte, 4096> raw, std::uint8_t mpsmin) noexcept {
  IdentifyControllerInfo info{};
  info.nn = ulib::endian::load_le32(raw, 516);
  info.mdts = std::to_integer<std::uint8_t>(raw[77]);

  if (info.mdts != 0) {
    std::uint32_t shift =
        std::min<std::uint32_t>(info.mdts, 20u) + std::min<std::uint32_t>(mpsmin, 15u);
    info.max_transfer_bytes =
        static_cast<std::size_t>(4096ull << std::min<std::uint32_t>(shift, 30u));
  }

  std::uint32_t ctratt = ulib::endian::load_le32(raw, 96);
  std::uint16_t oacs = ulib::endian::load_le16(raw, 256);
  std::uint16_t oncs = ulib::endian::load_le16(raw, 520);
  std::uint8_t vwc = std::to_integer<std::uint8_t>(raw[525]);
  info.supports_flush = (vwc & 1u) != 0;
  info.supports_dsm = (oncs & ONCS_DSM) != 0;
  info.supports_write_zeroes = (oncs & ONCS_WRITE_ZEROES) != 0;
  info.supports_fdp = ((ctratt & CTRATT_FDP) != 0) && ((oacs & OACS_DIRECTIVES) != 0);

  std::array<char, 40> raw_model{};
  for (std::size_t i = 0; i < 40; ++i) {
    auto ch = std::to_integer<std::uint8_t>(raw[24 + i]);
    raw_model[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : ' ';
  }

  std::size_t start = 0;
  while (start < raw_model.size() && raw_model[start] == ' ') {
    ++start;
  }

  std::size_t end = raw_model.size();
  while (end > start && raw_model[end - 1] == ' ') {
    --end;
  }

  std::size_t len = end - start;
  for (std::size_t i = 0; i < len; ++i) {
    info.model[i] = raw_model[start + i];
  }

  info.model[len] = '\0';

  return info;
}

struct IdentifyNamespaceInfo {
  std::uint64_t nsze{0};
  std::uint64_t ncap{0};
  std::uint32_t block_size{0};
  std::uint16_t metadata_size{0};
};

[[nodiscard]] constexpr sys::Result<IdentifyNamespaceInfo> parse_identify_namespace(
    std::span<const std::byte, 4096> raw) noexcept {
  std::uint64_t nsze = ulib::endian::load_le64(raw, 0);
  std::uint64_t ncap = ulib::endian::load_le64(raw, 8);
  if (nsze == 0) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  auto nlbaf = std::to_integer<std::uint8_t>(raw[25]);
  auto flbas_raw = std::to_integer<std::uint8_t>(raw[26]);
  // NVMe 2.0 puts bits [5:4] of the 6-bit LBA format index into FLBAS bits [6:5] when NLBAF > 15.
  auto flbas_idx =
      static_cast<std::uint8_t>((flbas_raw & 0x0F) | (nlbaf > 15 ? ((flbas_raw >> 1) & 0x30) : 0));
  if (flbas_idx > nlbaf || flbas_idx >= 64u) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  std::uint32_t lbaf = ulib::endian::load_le32(raw, 128 + static_cast<std::size_t>(flbas_idx) * 4);
  auto ms = static_cast<std::uint16_t>(lbaf & 0xFFFF);
  auto lbads = static_cast<std::uint8_t>((lbaf >> 16) & 0xFF);
  if (ms != 0 || lbads < 9u || lbads > 16u) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  return IdentifyNamespaceInfo{
      .nsze = nsze,
      .ncap = ncap,
      .block_size = std::uint32_t{1} << lbads,
      .metadata_size = ms,
  };
}

[[nodiscard]] constexpr sys::Result<std::size_t> populate_prp_pages(
    std::span<std::uint64_t> out_pages, std::span<const sys::DmaSegment> segs,
    std::size_t expected_pages, std::size_t page_size = 4096) noexcept {
  if (expected_pages == 0 || page_size == 0 || (page_size & (page_size - 1u)) != 0 ||
      expected_pages > out_pages.size()) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  std::uint64_t align_mask = static_cast<std::uint64_t>(page_size - 1);
  std::size_t page_idx = 0;

  for (const sys::DmaSegment& seg : segs) {
    if (page_idx >= expected_pages) {
      break;
    }

    if (seg.size_bytes == 0) {
      continue;
    }

    if ((seg.phys_addr & align_mask) != 0 || (seg.size_bytes & align_mask) != 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    for (std::size_t off = 0; off < seg.size_bytes && page_idx < expected_pages; off += page_size) {
      out_pages[page_idx++] = seg.phys_addr + off;
    }
  }

  if (page_idx < expected_pages) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  return page_idx;
}
}  // namespace user::nvme

export namespace user::nvme {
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
  bool m_supports_fdp{false};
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
