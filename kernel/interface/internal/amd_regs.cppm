export module erebus.kernel:priv_amd_regs;

import std;

export namespace kernel::hw::iommu::amd::regs {
inline constexpr std::size_t DEVICE_TABLE_BASE = 0x0000;
inline constexpr std::size_t COMMAND_BASE = 0x0008;
inline constexpr std::size_t EVENT_LOG_BASE = 0x0010;
inline constexpr std::size_t CONTROL = 0x0018;
inline constexpr std::size_t EXTENDED_FEATURES = 0x0030;
inline constexpr std::size_t EVENT_INTERRUPT_XT = 0x0170;
inline constexpr std::size_t EXTENDED_FEATURES_2 = 0x01A0;
inline constexpr std::size_t COMMAND_HEAD = 0x2000;
inline constexpr std::size_t COMMAND_TAIL = 0x2008;
inline constexpr std::size_t EVENT_HEAD = 0x2010;
inline constexpr std::size_t EVENT_TAIL = 0x2018;
inline constexpr std::size_t STATUS = 0x2020;
inline constexpr std::size_t REGISTER_BYTES = 0x4000;

// Control register.
inline constexpr std::uint64_t IOMMU_ENABLE = 1ul << 0;
inline constexpr std::uint64_t EVENT_LOG_ENABLE = 1ul << 2;
inline constexpr std::uint64_t EVENT_INTERRUPT_ENABLE = 1ul << 3;
inline constexpr std::uint64_t INV_TIMEOUT_1S = 5ul << 5;
inline constexpr std::uint64_t COHERENT = 1ul << 10;
inline constexpr std::uint64_t COMMAND_ENABLE = 1ul << 12;
inline constexpr std::uint64_t GUEST_TRANSLATION_ENABLE = 1ul << 16;
inline constexpr std::uint64_t GUEST_APIC_ENABLE = 1ul << 17;
inline constexpr unsigned REMAP_MODE_SHIFT = 43;
inline constexpr std::uint64_t REMAP_MODE_MASK = 3ul << REMAP_MODE_SHIFT;
inline constexpr std::uint64_t REMAP_MODE_2048 = 1ul << REMAP_MODE_SHIFT;
inline constexpr std::uint64_t X2APIC_ENABLE = 1ul << 50;
inline constexpr std::uint64_t INTCAPXT_ENABLE = 1ul << 51;
inline constexpr std::uint64_t GCR3_IS_GPA = 1ul << 58;

// Extended features.
inline constexpr std::uint64_t EFR_X2APIC = 1ul << 2;
inline constexpr std::uint64_t EFR_GUEST_TRANSLATION = 1ul << 4;
inline constexpr std::uint64_t EFR_INVALIDATE_ALL = 1ul << 6;
inline constexpr std::uint64_t EFR_GUEST_APIC = 1ul << 7;
inline constexpr unsigned EFR_GLX_SHIFT = 14;
inline constexpr unsigned EFR_PASMAX_SHIFT = 32;
inline constexpr std::uint64_t EFR_GUEST_IO = 1ul << 48;
inline constexpr std::uint64_t EFR2_GCR3_IS_GPA = 1ul << 3;
inline constexpr unsigned EFR2_REMAP_SHIFT = 8;

inline constexpr std::uint32_t MSI_LOGICAL_DESTINATION = 1u << 2;

// Status register (W1C for [2:0], RO for [4:3]).
inline constexpr std::uint64_t STATUS_EVENT_OVERFLOW = 1ul << 0;
inline constexpr std::uint64_t STATUS_EVENT_LOG_INT = 1ul << 1;
inline constexpr std::uint64_t STATUS_COM_WAIT_INT = 1ul << 2;
inline constexpr std::uint64_t STATUS_EVENT_LOG_RUN = 1ul << 3;
inline constexpr std::uint64_t STATUS_CMD_BUF_RUN = 1ul << 4;

// IRTE bits.
inline constexpr std::uint64_t IRTE_REMAP_EN = 1ul << 0;
inline constexpr std::uint64_t IRTE_RQ_EOI = 1ul << 5;

// Device Table Entry bits.
inline constexpr std::uint64_t DTE_VALID = 1ul << 0;
inline constexpr std::uint64_t DTE_TRANSLATE = 1ul << 1;
inline constexpr unsigned DTE_MODE_SHIFT = 9;
inline constexpr std::uint64_t DTE_READ = 1ul << 61;
inline constexpr std::uint64_t DTE_WRITE = 1ul << 62;
inline constexpr std::uint64_t DTE_GUEST_UNTAGGED = 1ul << 54;
inline constexpr std::uint64_t DTE_GUEST = 1ul << 55;
inline constexpr unsigned DTE_GLX_SHIFT = 56;
inline constexpr std::uint64_t DTE_GCR3_LOW = 7ul << 58;

inline constexpr std::uint64_t DTE_IOTLB = 1ul << 32;
inline constexpr std::uint64_t DTE_GCR3_HIGH = (0xFFFFul << 16) | (0x1F'FFFFul << 43);

inline constexpr std::uint64_t DTE_INTERRUPTS_VALID = 1ul << 0;
inline constexpr unsigned DTE_TABLE_LENGTH_SHIFT = 1;
inline constexpr std::uint64_t DTE_GUEST_LEVELS = 3ul << 54;
inline constexpr std::uint64_t DTE_REMAP = 2ul << 60;
inline constexpr std::uint64_t GCR3_VALID = 1ul << 0;

inline constexpr std::size_t DEVICES = 65536;
inline constexpr std::size_t DTE_WORDS = 4;
inline constexpr std::uint8_t DEVICE_TABLE_ORDER = 9;
inline constexpr std::uint32_t RING_ENTRIES = 256;
inline constexpr std::uint64_t RING_LENGTH = 8ul << 56;
inline constexpr std::uint8_t PLAIN_IRT_LENGTH = 9;
inline constexpr std::uint8_t MAX_IRT_LENGTH = 11;
inline constexpr std::uint32_t MAX_IRT_ENTRIES = 1u << MAX_IRT_LENGTH;
inline constexpr std::uint8_t LEVELS = 4;
}  // namespace kernel::hw::iommu::amd::regs
