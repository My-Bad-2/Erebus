module;

#include <macros/bitfield.hpp>

export module erebus.svc.ahci;

export import erebus.api;
export import erebus.base;
export import erebus.blk_server;
export import erebus.containers;
export import erebus.dma;
import erebus.libc;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::ahci {
inline constexpr std::uint8_t PCI_CLASS_STORAGE = erebus::pci::CLASS_STORAGE;
inline constexpr std::uint8_t PCI_SUBCLASS_SATA = erebus::pci::SUBCLASS_SATA;
inline constexpr std::uint8_t PCI_PROGIF_AHCI = erebus::pci::PROGIF_AHCI;

// Generic Host Control registers (BAR5 ABAR, AHCI 1.3.1 §3.1).
namespace hba_reg {
inline constexpr std::size_t CAP = 0x00;   // Host Capabilities
inline constexpr std::size_t GHC = 0x04;   // Global Host Control
inline constexpr std::size_t IS = 0x08;    // Interrupt Status
inline constexpr std::size_t PI = 0x0C;    // Ports Implemented
inline constexpr std::size_t VS = 0x10;    // Version
inline constexpr std::size_t CAP2 = 0x24;  // Host Capabilities Extended
inline constexpr std::size_t BOHC = 0x28;  // BIOS/OS Handoff Control and Status
inline constexpr std::size_t PORT_BASE = 0x100;
inline constexpr std::size_t PORT_STRIDE = 0x80;
}  // namespace hba_reg

// Per-port register offsets (AHCI 1.3.1 §3.3).
namespace port_reg {
inline constexpr std::size_t CLB = 0x00;   // Command List Base Address (lower 32)
inline constexpr std::size_t CLBU = 0x04;  // Command List Base Address (upper 32)
inline constexpr std::size_t FB = 0x08;    // FIS Base Address (lower 32)
inline constexpr std::size_t FBU = 0x0C;   // FIS Base Address (upper 32)
inline constexpr std::size_t IS = 0x10;    // Interrupt Status
inline constexpr std::size_t IE = 0x14;    // Interrupt Enable
inline constexpr std::size_t CMD = 0x18;   // Command and Status
inline constexpr std::size_t TFD = 0x20;   // Task File Data
inline constexpr std::size_t SIG = 0x24;   // Signature
inline constexpr std::size_t SSTS = 0x28;  // SATA Status
inline constexpr std::size_t SCTL = 0x2C;  // SATA Control
inline constexpr std::size_t SERR = 0x30;  // SATA Error
inline constexpr std::size_t SACT = 0x34;  // SATA Active
inline constexpr std::size_t CI = 0x38;    // Command Issue
inline constexpr std::size_t SNTF = 0x3C;  // SATA Notification
inline constexpr std::size_t FBS = 0x40;   // FIS-based Switching Control
inline constexpr std::size_t MIN_MAPPED_END = 0x40;
}  // namespace port_reg

class HbaCapReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit HbaCapReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RO(std::uint8_t, np, 0, 5)
  BF_RO(std::uint8_t, ncs, 8, 5)
  BF_RO(std::uint8_t, iss, 20, 4)
  BF_BIT_RO(sss, 27)
  BF_BIT_RO(sncq, 30)
  BF_BIT_RO(s64a, 31)

  [[nodiscard]] constexpr std::uint8_t max_ports() const noexcept {
    return static_cast<std::uint8_t>(get_np() + 1u);
  }

  [[nodiscard]] constexpr std::uint8_t cmd_slots() const noexcept {
    return static_cast<std::uint8_t>(get_ncs() + 1u);
  }
};

class HbaGhcReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit HbaGhcReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RW(hr, 0)
  BF_BIT_RW(ie, 1)
  BF_BIT_RO(mrsm, 2)
  BF_BIT_RW(ae, 31)
};

class HbaCap2Reg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit HbaCap2Reg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RO(boh, 0)
};

class HbaBohcReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit HbaBohcReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RW(bos, 0)
  BF_BIT_RW(oos, 1)
  BF_BIT_RW(sooe, 2)
  BF_BIT_W1C(ooc, 3)
  BF_BIT_RW(bb, 4)
};

inline constexpr std::uint8_t PXCMD_ICC_ACTIVE = 1u;

class PortCmdReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit PortCmdReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RW(st, 0)
  BF_BIT_RW(sud, 1)
  BF_BIT_RW(pod, 2)
  BF_BIT_RW(clo, 3)
  BF_BIT_RW(fre, 4)
  BF_BIT_RO(fr, 14)
  BF_BIT_RO(cr, 15)
  BF_BIT_RW(atapi, 24)
  BF_BIT_RW(dlae, 25)
  BF_BIT_RW(alpe, 26)
  BF_BIT_RW(asp, 27)
  BF_RW(std::uint8_t, icc, 28, 4)
};

class PortTfdReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit PortTfdReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RO(err, 0)
  BF_BIT_RO(drq, 3)
  BF_BIT_RO(bsy, 7)
  BF_RO(std::uint8_t, status, 0, 8)
  BF_RO(std::uint8_t, error_code, 8, 8)

  [[nodiscard]] constexpr bool is_busy() const noexcept { return get_bsy() || get_drq(); }
};

inline constexpr std::uint8_t SSTS_DET_PRESENT_PHY = 3u;
inline constexpr std::uint8_t SSTS_IPM_ACTIVE = 1u;

class PortSstsReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit PortSstsReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RO(std::uint8_t, det, 0, 4)
  BF_RO(std::uint8_t, spd, 4, 4)
  BF_RO(std::uint8_t, ipm, 8, 4)

  [[nodiscard]] constexpr std::string_view speed_str() const noexcept {
    switch (get_spd()) {
      case 1:
        return "1.5 Gbps";
      case 2:
        return "3.0 Gbps";
      case 3:
        return "6.0 Gbps";
      default:
        return "unknown";
    }
  }
};

inline constexpr std::uint8_t SCTL_DET_NONE = 0u;
inline constexpr std::uint8_t SCTL_DET_COMRESET = 1u;

class PortSctlReg {
  std::uint32_t m_data{0};

 public:
  constexpr explicit PortSctlReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, det, 0, 4)
  BF_RW(std::uint8_t, spd, 4, 4)
  BF_RW(std::uint8_t, ipm, 8, 4)
};

class PortIsReg {
  std::uint32_t m_data{0};

 public:
  static constexpr std::uint32_t FATAL_ERR_MASK = (1u << 27) | (1u << 28) | (1u << 29) | (1u << 30);
  static constexpr std::uint32_t DEFAULT_IE_MASK =
      (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | FATAL_ERR_MASK;

  constexpr explicit PortIsReg(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_W1C(dhrs, 0)
  BF_BIT_W1C(pss, 1)
  BF_BIT_W1C(dss, 2)
  BF_BIT_W1C(sdbs, 3)
  BF_BIT_RO(ufs, 4)
  BF_BIT_W1C(dps, 5)
  BF_BIT_W1C(ofs, 24)
  BF_BIT_W1C(infs, 26)
  BF_BIT_W1C(ifs, 27)
  BF_BIT_W1C(hbds, 28)
  BF_BIT_W1C(hbfs, 29)
  BF_BIT_W1C(tfes, 30)

  [[nodiscard]] constexpr bool has_fatal_error() const noexcept {
    return (m_data & FATAL_ERR_MASK) != 0;
  }
};

// SATA device signatures (AHCI 1.3.1 §3.3.9).
inline constexpr std::uint32_t SATA_SIG_ATA = 0x00000101u;
inline constexpr std::uint32_t SATA_SIG_ATAPI = 0xEB140101u;
inline constexpr std::uint32_t SATA_SIG_SEMB = 0xC33C0101u;
inline constexpr std::uint32_t SATA_SIG_PM = 0x96690101u;

// ATA command opcodes.
inline constexpr std::uint8_t ATA_CMD_DSM = 0x06;
inline constexpr std::uint8_t ATA_DSM_FEATURE_TRIM = 0x01;
inline constexpr std::uint8_t ATA_CMD_READ_DMA = 0xC8;
inline constexpr std::uint8_t ATA_CMD_WRITE_DMA = 0xCA;
inline constexpr std::uint8_t ATA_CMD_FLUSH_CACHE = 0xE7;
inline constexpr std::uint8_t ATA_CMD_READ_DMA_EXT = 0x25;
inline constexpr std::uint8_t ATA_CMD_WRITE_DMA_EXT = 0x35;
inline constexpr std::uint8_t ATA_CMD_FLUSH_CACHE_EXT = 0xEA;
inline constexpr std::uint8_t ATA_CMD_IDENTIFY = 0xEC;

inline constexpr std::uint8_t FIS_TYPE_REG_H2D = 0x27;

inline constexpr std::uint32_t PRDT_MAX_BYTES = 4u * 1024u * 1024u;
inline constexpr std::uint32_t PRDT_IOC = 1u << 31;
inline constexpr std::uint16_t CMD_HDR_WRITE = 1u << 6;

inline constexpr std::uint32_t LBA28_MAX_SECTORS = 255u;
inline constexpr std::uint32_t LBA48_MAX_SECTORS = 65535u;
inline constexpr std::uint64_t LBA28_MAX_LBA = 1ull << 28;
inline constexpr std::uint64_t LBA48_MAX_LBA = 1ull << 48;

inline constexpr std::size_t DSM_SECTOR_BYTES = 512u;
inline constexpr std::size_t DSM_ENTRIES_PER_SECTOR = 64u;
inline constexpr std::uint32_t DSM_MAX_RANGE_SECTORS = 65535u;

struct alignas(32) CmdHeader {
  std::uint16_t flags{0};  // bits [4:0] CFL (in DWORDs), bit 6 Write
  std::uint16_t prdtl{0};  // PRDT entry count
  std::uint32_t prdbc{0};  // PRD byte count transferred
  std::uint32_t ctba{0};   // Command Table Base Address (lower 32)
  std::uint32_t ctbau{0};  // Command Table Base Address (upper 32)
  std::uint32_t reserved[4]{};
};
static_assert(sizeof(CmdHeader) == 32);

struct alignas(16) PrdtEntry {
  std::uint32_t dba{0};   // Data Base Address (lower 32)
  std::uint32_t dbau{0};  // Data Base Address (upper 32)
  std::uint32_t reserved{0};
  std::uint32_t dbc{0};  // Byte count minus 1 (bits [21:0]), bit 31 = Interrupt on Completion
};
static_assert(sizeof(PrdtEntry) == 16);

struct FisRegH2D {
  std::uint8_t fis_type{FIS_TYPE_REG_H2D};
  std::uint8_t pmport_c{0x80};  // bit 7 = Command (1)
  std::uint8_t command{0};
  std::uint8_t featurel{0};
  std::uint8_t lba0{0};
  std::uint8_t lba1{0};
  std::uint8_t lba2{0};
  std::uint8_t device{0};
  std::uint8_t lba3{0};
  std::uint8_t lba4{0};
  std::uint8_t lba5{0};
  std::uint8_t featureh{0};
  std::uint8_t countl{0};
  std::uint8_t counth{0};
  std::uint8_t icc{0};
  std::uint8_t control{0};
  std::uint8_t reserved[4]{};

  [[nodiscard]] static constexpr FisRegH2D identify() noexcept {
    return FisRegH2D{.command = ATA_CMD_IDENTIFY, .device = 0};
  }

  [[nodiscard]] static constexpr FisRegH2D flush(bool use_ext) noexcept {
    return FisRegH2D{
        .command = use_ext ? ATA_CMD_FLUSH_CACHE_EXT : ATA_CMD_FLUSH_CACHE,
        .device = 0,
    };
  }

  [[nodiscard]] static constexpr FisRegH2D dma_rw(bool is_write, std::uint64_t lba,
                                                  std::uint16_t count, bool lba48) noexcept {
    if (!lba48) {
      return FisRegH2D{
          .command = is_write ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA,
          .lba0 = static_cast<std::uint8_t>(lba & 0xFFu),
          .lba1 = static_cast<std::uint8_t>((lba >> 8) & 0xFFu),
          .lba2 = static_cast<std::uint8_t>((lba >> 16) & 0xFFu),
          .device = static_cast<std::uint8_t>(0xE0u | ((lba >> 24) & 0x0Fu)),
          .countl = static_cast<std::uint8_t>(count & 0xFFu),
      };
    }

    return FisRegH2D{
        .command = is_write ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT,
        .lba0 = static_cast<std::uint8_t>(lba & 0xFFu),
        .lba1 = static_cast<std::uint8_t>((lba >> 8) & 0xFFu),
        .lba2 = static_cast<std::uint8_t>((lba >> 16) & 0xFFu),
        .device = 1u << 6,
        .lba3 = static_cast<std::uint8_t>((lba >> 24) & 0xFFu),
        .lba4 = static_cast<std::uint8_t>((lba >> 32) & 0xFFu),
        .lba5 = static_cast<std::uint8_t>((lba >> 40) & 0xFFu),
        .countl = static_cast<std::uint8_t>(count & 0xFFu),
        .counth = static_cast<std::uint8_t>((count >> 8) & 0xFFu),
    };
  }

  [[nodiscard]] static constexpr FisRegH2D dsm_trim(std::uint16_t range_blocks_512b) noexcept {
    return FisRegH2D{
        .command = ATA_CMD_DSM,
        .featurel = ATA_DSM_FEATURE_TRIM,
        .device = 1u << 6,
        .countl = static_cast<std::uint8_t>(range_blocks_512b & 0xFFu),
        .counth = static_cast<std::uint8_t>((range_blocks_512b >> 8) & 0xFFu),
    };
  }
};
static_assert(sizeof(FisRegH2D) == 20);

struct IdentifyInfo {
  std::uint64_t sector_count{0};
  std::uint32_t block_size{512};
  bool lba48{false};
  bool supports_flush{false};
  bool supports_flush_ext{false};
  bool supports_trim{false};
  std::uint16_t max_dsm_blocks{1};
  bool supports_ncq{false};
  std::uint8_t ncq_depth{1};
  std::array<char, 41> model{};

  [[nodiscard]] constexpr std::string_view model_view() const noexcept {
    std::size_t len = 0;
    while (len < model.size() - 1 && model[len] != '\0') {
      ++len;
    }

    return {model.data(), len};
  }
};

[[nodiscard]] constexpr sys::Result<IdentifyInfo> parse_identify(
    std::span<const std::uint16_t, 256> words) noexcept {
  IdentifyInfo info{};

  // Word 83 bits [15:14] must be 01b when valid.
  std::uint16_t w83 = words[83];
  bool w83_valid = (w83 & 0xC000u) == 0x4000u;
  info.lba48 = w83_valid && (w83 & (1u << 10)) != 0;

  if (info.lba48) {
    std::uint64_t raw_lba48 = static_cast<std::uint64_t>(words[100]) |
                              (static_cast<std::uint64_t>(words[101]) << 16) |
                              (static_cast<std::uint64_t>(words[102]) << 32) |
                              (static_cast<std::uint64_t>(words[103]) << 48);
    info.sector_count = raw_lba48 & 0x0000'FFFF'FFFF'FFFFull;
  } else {
    std::uint64_t raw_lba28 =
        static_cast<std::uint64_t>(words[60]) | (static_cast<std::uint64_t>(words[61]) << 16);
    info.sector_count = raw_lba28 & 0x0FFF'FFFFull;
  }

  if (info.sector_count == 0) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  std::uint16_t w106 = words[106];
  if ((w106 & 0xC000u) == 0x4000u && (w106 & (1u << 12)) != 0) {
    std::uint64_t words_per_sector =
        static_cast<std::uint64_t>(words[117]) | (static_cast<std::uint64_t>(words[118]) << 16);
    std::uint64_t bytes = words_per_sector * 2ull;
    if (bytes >= 512 && bytes <= 4096 && std::has_single_bit(bytes)) {
      info.block_size = static_cast<std::uint32_t>(bytes);
    }
  }

  info.supports_flush = w83_valid && (w83 & (1u << 12)) != 0;
  info.supports_flush_ext = w83_valid && (w83 & (1u << 13)) != 0;
  info.supports_trim = info.lba48 && (words[169] & 1u) != 0;
  info.max_dsm_blocks = words[105] != 0 ? words[105] : std::uint16_t{1};

  std::uint16_t w76 = words[76];
  info.supports_ncq = (w76 != 0 && w76 != 0xFFFFu && (w76 & (1u << 8)) != 0);
  info.ncq_depth = info.supports_ncq ? static_cast<std::uint8_t>((words[75] & 0x1Fu) + 1u) : 1u;

  std::array<char, 40> raw_model{};
  for (std::size_t i = 0; i < 20; ++i) {
    std::uint16_t w = words[27 + i];
    auto hi = static_cast<unsigned char>(w >> 8);
    auto lo = static_cast<unsigned char>(w & 0xFFu);
    raw_model[i * 2] = (hi >= 0x20u && hi <= 0x7Eu) ? static_cast<char>(hi) : ' ';
    raw_model[i * 2 + 1] = (lo >= 0x20u && lo <= 0x7Eu) ? static_cast<char>(lo) : ' ';
  }

  std::size_t start = 0;
  while (start < raw_model.size() && raw_model[start] == ' ') {
    ++start;
  }

  std::size_t end = raw_model.size();
  while (end > start && raw_model[end - 1] == ' ') {
    --end;
  }

  std::size_t out_len = end - start;
  for (std::size_t i = 0; i < out_len; ++i) {
    info.model[i] = raw_model[start + i];
  }
  info.model[out_len] = '\0';

  return info;
}

[[nodiscard]] constexpr sys::Result<std::uint16_t> build_prdt(std::span<PrdtEntry> out,
                                                              std::span<const sys::DmaSegment> segs,
                                                              std::size_t byte_len,
                                                              bool s64a) noexcept {
  if (byte_len == 0) {
    return std::uint16_t{0};
  }

  // AHCI PRDT byte count (DBC) is even-sized (word-aligned, bit 0 is always 1 in DBC-1).
  if ((byte_len & 1u) != 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint16_t prdt_count = 0;
  std::size_t remaining = byte_len;

  for (const sys::DmaSegment& seg : segs) {
    if (remaining == 0) {
      break;
    }

    if (seg.size_bytes == 0) {
      continue;
    }

    if ((seg.phys_addr & 1u) != 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    std::uint64_t seg_addr = seg.phys_addr;
    std::size_t seg_rem = static_cast<std::size_t>(seg.size_bytes);

    while (seg_rem > 0 && remaining > 0) {
      if (prdt_count >= out.size()) [[unlikely]] {
        return std::unexpected(sys::Error::OutOfBounds);
      }

      std::size_t chunk = std::min({remaining, seg_rem, static_cast<std::size_t>(PRDT_MAX_BYTES)});
      chunk &= ~1ul;
      if (chunk == 0) [[unlikely]] {
        return std::unexpected(sys::Error::InvalidArgument);
      }

      std::uint64_t end_addr = seg_addr + static_cast<std::uint64_t>(chunk - 1);
      if (!s64a && (end_addr >> 32) != 0) [[unlikely]] {
        return std::unexpected(sys::Error::OutOfBounds);
      }

      remaining -= chunk;
      bool is_last = (remaining == 0);
      out[prdt_count] = PrdtEntry{
          .dba = static_cast<std::uint32_t>(seg_addr),
          .dbau = s64a ? static_cast<std::uint32_t>(seg_addr >> 32) : 0u,
          .reserved = 0,
          .dbc = static_cast<std::uint32_t>(chunk - 1) | (is_last ? PRDT_IOC : 0u),
      };

      seg_addr += chunk;
      seg_rem -= chunk;
      ++prdt_count;
    }
  }

  if (remaining != 0) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  return prdt_count;
}

struct TrimFillResult {
  std::uint32_t blocks_packed{0};
  std::uint16_t range_blocks_512b{0};
};

[[nodiscard]] inline TrimFillResult fill_dsm_trim_ranges(std::uint64_t start_lba,
                                                         std::uint32_t block_count,
                                                         std::span<std::byte> out_buf,
                                                         std::uint16_t max_512b_blocks) noexcept {
  if (block_count == 0 || max_512b_blocks == 0) {
    return {};
  }

  std::size_t buf_sectors = out_buf.size() / DSM_SECTOR_BYTES;
  std::size_t max_sectors =
      std::min<std::size_t>({static_cast<std::size_t>(max_512b_blocks), buf_sectors,
                             static_cast<std::size_t>(LBA48_MAX_SECTORS)});
  if (max_sectors == 0) {
    return {};
  }

  std::size_t max_entries = max_sectors * DSM_ENTRIES_PER_SECTOR;
  std::size_t entry_idx = 0;
  std::uint32_t packed = 0;
  std::uint64_t lba = start_lba;

  while (packed < block_count && entry_idx < max_entries) {
    std::uint32_t chunk = std::min(block_count - packed, DSM_MAX_RANGE_SECTORS);
    std::uint64_t entry =
        (lba & 0x0000'FFFF'FFFF'FFFFull) | (static_cast<std::uint64_t>(chunk) << 48);
    std::memcpy(out_buf.data() + entry_idx * sizeof(entry), &entry, sizeof(entry));
    lba += chunk;
    packed += chunk;
    ++entry_idx;
  }

  if (entry_idx == 0) {
    return {};
  }

  std::size_t sectors_used = (entry_idx + DSM_ENTRIES_PER_SECTOR - 1) / DSM_ENTRIES_PER_SECTOR;
  std::size_t used_bytes = entry_idx * sizeof(std::uint64_t);
  std::size_t total_bytes = sectors_used * DSM_SECTOR_BYTES;
  if (total_bytes > used_bytes) {
    std::memset(out_buf.data() + used_bytes, 0, total_bytes - used_bytes);
  }

  return TrimFillResult{
      .blocks_packed = packed,
      .range_blocks_512b = static_cast<std::uint16_t>(sectors_used),
  };
}
}  // namespace user::ahci

export namespace user::ahci {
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
