#pragma once

#include <string.h>

#include <algorithm>
#include <array>
#include <bitfield.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::nvme {
inline constexpr std::uint8_t PCI_CLASS_STORAGE = 0x01;
inline constexpr std::uint8_t PCI_SUBCLASS_NVME = 0x08;
inline constexpr std::uint8_t PCI_PROGIF_NVME = 0x02;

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
    const std::uint64_t units = std::clamp<std::uint64_t>(get_to(), 4, 60);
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

// Identify Controller ONCS bits & Dataset Management attributes.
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

  [[nodiscard]] static constexpr SqEntry identify_active_ns_list(std::uint64_t prp1) noexcept {
    return SqEntry{
        .opcode = ADMIN_IDENTIFY,
        .nsid = 0,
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
    const std::uint32_t sq0 = sq_count > 0 ? static_cast<std::uint32_t>(sq_count - 1u) : 0u;
    const std::uint32_t cq0 = cq_count > 0 ? static_cast<std::uint32_t>(cq_count - 1u) : 0u;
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

  [[nodiscard]] static constexpr SqEntry rw(bool is_write, std::uint32_t nsid, std::uint64_t lba,
                                            std::uint32_t block_count, std::uint64_t prp1,
                                            std::uint64_t prp2) noexcept {
    return SqEntry{
        .opcode = is_write ? NVM_WRITE : NVM_READ,
        .nsid = nsid,
        .prp1 = prp1,
        .prp2 = prp2,
        .cdw10 = static_cast<std::uint32_t>(lba),
        .cdw11 = static_cast<std::uint32_t>(lba >> 32),
        .cdw12 = block_count - 1u,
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

namespace detail {
[[nodiscard]] constexpr std::uint16_t read_u16_le(std::span<const std::byte, 4096> raw,
                                                  std::size_t off) noexcept {
  return static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(raw[off])) |
         static_cast<std::uint16_t>(
             static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(raw[off + 1])) << 8);
}

[[nodiscard]] constexpr std::uint32_t read_u32_le(std::span<const std::byte, 4096> raw,
                                                  std::size_t off) noexcept {
  return static_cast<std::uint32_t>(read_u16_le(raw, off)) |
         (static_cast<std::uint32_t>(read_u16_le(raw, off + 2)) << 16);
}

[[nodiscard]] constexpr std::uint64_t read_u64_le(std::span<const std::byte, 4096> raw,
                                                  std::size_t off) noexcept {
  return static_cast<std::uint64_t>(read_u32_le(raw, off)) |
         (static_cast<std::uint64_t>(read_u32_le(raw, off + 4)) << 32);
}
}  // namespace detail

struct IdentifyControllerInfo {
  std::uint32_t nn{0};
  std::uint8_t mdts{0};
  std::size_t max_transfer_bytes{0};  // 0 = unlimited
  bool supports_flush{false};
  bool supports_dsm{false};
  bool supports_write_zeroes{false};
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
  info.nn = detail::read_u32_le(raw, 516);
  info.mdts = std::to_integer<std::uint8_t>(raw[77]);

  if (info.mdts != 0) {
    const std::uint32_t shift =
        std::min<std::uint32_t>(info.mdts, 20u) + std::min<std::uint32_t>(mpsmin, 15u);
    info.max_transfer_bytes =
        static_cast<std::size_t>(4096ull << std::min<std::uint32_t>(shift, 30u));
  }

  const std::uint16_t oncs = detail::read_u16_le(raw, 520);
  const std::uint8_t vwc = std::to_integer<std::uint8_t>(raw[525]);
  info.supports_flush = (vwc & 1u) != 0;
  info.supports_dsm = (oncs & ONCS_DSM) != 0;
  info.supports_write_zeroes = (oncs & ONCS_WRITE_ZEROES) != 0;

  std::array<char, 40> raw_model{};
  for (std::size_t i = 0; i < 40; ++i) {
    const auto ch = std::to_integer<std::uint8_t>(raw[24 + i]);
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

  const std::size_t len = end - start;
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
  const std::uint64_t nsze = detail::read_u64_le(raw, 0);
  const std::uint64_t ncap = detail::read_u64_le(raw, 8);
  if (nsze == 0) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  const auto nlbaf = std::to_integer<std::uint8_t>(raw[25]);
  const auto flbas_raw = std::to_integer<std::uint8_t>(raw[26]);
  // NVMe 2.0 puts bits [5:4] of the 6-bit LBA format index into FLBAS bits [6:5] when NLBAF > 15.
  const auto flbas_idx =
      static_cast<std::uint8_t>((flbas_raw & 0x0F) | (nlbaf > 15 ? ((flbas_raw >> 1) & 0x30) : 0));
  if (flbas_idx > nlbaf || flbas_idx >= 64u) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  std::uint32_t lbaf = detail::read_u32_le(raw, 128 + static_cast<std::size_t>(flbas_idx) * 4);
  const auto ms = static_cast<std::uint16_t>(lbaf & 0xFFFF);
  const auto lbads = static_cast<std::uint8_t>((lbaf >> 16) & 0xFF);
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

  const std::uint64_t align_mask = static_cast<std::uint64_t>(page_size - 1);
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
