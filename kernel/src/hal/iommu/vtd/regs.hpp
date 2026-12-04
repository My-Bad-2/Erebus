#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace kernel::hw::iommu::vtd {
namespace regs {
inline constexpr std::size_t CAP = 0x08;
inline constexpr std::size_t ECAP = 0x10;
inline constexpr std::size_t GCMD = 0x18;
inline constexpr std::size_t GSTS = 0x1C;
inline constexpr std::size_t RTADDR = 0x20;
inline constexpr std::size_t FSTS = 0x34;
inline constexpr std::size_t FECTL = 0x38;
inline constexpr std::size_t FEDATA = 0x3C;
inline constexpr std::size_t FEADDR = 0x40;
inline constexpr std::size_t FEUADDR = 0x44;
inline constexpr std::size_t PMEN = 0x64;
inline constexpr std::size_t IQT = 0x88;
inline constexpr std::size_t IQA = 0x90;
inline constexpr std::size_t IRTA = 0xB8;
inline constexpr std::size_t MIN_REGISTER_BYTES = 0x1000;

inline constexpr std::uint16_t BRIDGE_SECONDARY_BUS = 0x19;
inline constexpr std::uint16_t BRIDGE_SUBORDINATE_BUS = 0x1A;

// GCMD/GSTS enable bits (write-only GCMD requires preserving active enables; CFI kept 0 to block
// unremapped compatibility interrupts once IRE is enabled).
inline constexpr std::uint32_t TE = 1u << 31;
inline constexpr std::uint32_t SRTP = 1u << 30;
inline constexpr std::uint32_t WBF = 1u << 27;
inline constexpr std::uint32_t QIE = 1u << 26;
inline constexpr std::uint32_t IRE = 1u << 25;
inline constexpr std::uint32_t SIRTP = 1u << 24;
inline constexpr std::uint32_t ENABLES = TE | QIE | IRE;

inline constexpr std::uint32_t FSTS_PFO = 1u << 0;
inline constexpr std::uint32_t FSTS_PPF = 1u << 1;
inline constexpr std::uint32_t FSTS_IQE = 1u << 4;
inline constexpr std::uint32_t FSTS_ICE = 1u << 5;
inline constexpr std::uint32_t FSTS_ITE = 1u << 6;
inline constexpr std::uint32_t FSTS_QI_ERRORS = FSTS_IQE | FSTS_ICE | FSTS_ITE;
inline constexpr std::uint32_t FECTL_IM = 1u << 31;
inline constexpr std::uint32_t PMEN_EPM = 1u << 31;
inline constexpr std::uint32_t PMEN_PRS = 1u << 0;

inline constexpr std::uint64_t PRESENT = 1u << 0;
inline constexpr std::uint64_t TABLE_ADDRESS = ~std::uint64_t{0xFFF};

inline constexpr std::uint64_t CONTEXT_DEVICE_TLB = 1u << 2;
inline constexpr std::uint64_t CONTEXT_PASIDS = 1u << 3;
inline constexpr std::uint64_t CONTEXT_DIRECTORY_SIZE = 2u << 9;  // PDTS: 2^(2 + 7) = 512 entries
inline constexpr std::uint32_t PASIDS_PER_TABLE = 64;
inline constexpr std::uint32_t MAX_PASID_BITS = 15;
inline constexpr std::uint64_t PASID_WALKS_SNOOP = 1u << 23;

inline constexpr std::uint32_t QUEUE_BYTES = 4096;
inline constexpr std::uint32_t MIN_IRT_ENTRIES = 1024;
inline constexpr std::uint32_t MAX_IRT_ENTRIES = 65536;
inline constexpr std::uint32_t IRT_ENTRIES_PER_CPU = 128;
inline constexpr std::uint32_t IRT_ENTRIES_FOR_PINS = 256;
}  // namespace regs

struct Caps {
  std::uint64_t cap{0};
  std::uint64_t ecap{0};

  [[nodiscard]] constexpr std::uint32_t domains() const noexcept {
    return std::uint32_t{1} << std::min<std::uint32_t>(16, 4 + 2 * (cap & 0x7));
  }

  [[nodiscard]] constexpr bool rwbf() const noexcept { return ((cap >> 4) & 1) != 0; }
  [[nodiscard]] constexpr bool caching_mode() const noexcept { return ((cap >> 7) & 1) != 0; }
  [[nodiscard]] constexpr std::uint32_t sagaw() const noexcept { return (cap >> 8) & 0x1F; }
  [[nodiscard]] constexpr std::uint32_t mgaw() const noexcept { return ((cap >> 16) & 0x3F) + 1; }
  [[nodiscard]] constexpr std::size_t fault_records() const noexcept {
    return ((cap >> 24) & 0x3FF) * 16;
  }

  [[nodiscard]] constexpr std::uint32_t fault_record_count() const noexcept {
    return ((cap >> 40) & 0xFF) + 1;
  }

  [[nodiscard]] constexpr std::uint32_t sllps() const noexcept { return (cap >> 34) & 0xFu; }
  [[nodiscard]] constexpr std::uint32_t mamv() const noexcept { return (cap >> 48) & 0x3Fu; }
  [[nodiscard]] constexpr std::uint64_t drain() const noexcept {
    return (((cap >> 55) & 1) << 7) | (((cap >> 54) & 1) << 6);
  }

  [[nodiscard]] constexpr bool coherent() const noexcept { return (ecap & 1) != 0; }
  [[nodiscard]] constexpr bool queued() const noexcept { return ((ecap >> 1) & 1) != 0; }
  [[nodiscard]] constexpr bool device_tlb() const noexcept { return ((ecap >> 2) & 1) != 0; }
  [[nodiscard]] constexpr bool remaps_interrupts() const noexcept { return ((ecap >> 3) & 1) != 0; }
  [[nodiscard]] constexpr bool extended_ids() const noexcept { return ((ecap >> 4) & 1) != 0; }
  [[nodiscard]] constexpr bool passthrough() const noexcept { return ((ecap >> 6) & 1) != 0; }
  [[nodiscard]] constexpr std::size_t iotlb_offset() const noexcept {
    return ((ecap >> 8) & 0x3FF) * 16;
  }

  [[nodiscard]] constexpr bool nests() const noexcept { return ((ecap >> 26) & 1) != 0; }
  [[nodiscard]] constexpr std::uint32_t pasid_bits() const noexcept {
    return ((ecap >> 40) & 1) != 0 ? static_cast<std::uint32_t>((ecap >> 35) & 0x1F) + 1 : 0;
  }

  [[nodiscard]] constexpr bool throttles_device_tlb() const noexcept {
    return ((ecap >> 41) & 1) != 0;
  }

  [[nodiscard]] constexpr bool scalable() const noexcept { return ((ecap >> 43) & 1) != 0; }
  [[nodiscard]] constexpr bool second_stage() const noexcept { return ((ecap >> 46) & 1) != 0; }
  [[nodiscard]] constexpr bool first_stage() const noexcept { return ((ecap >> 47) & 1) != 0; }
  [[nodiscard]] constexpr bool scalable_coherent() const noexcept {
    return ((ecap >> 48) & 1) != 0;
  }
};

enum class Stage : std::uint8_t {
  First = 1,
  Second = 2,
  Nested = 3,
  PassThrough = 4,
};
}  // namespace kernel::hw::iommu::vtd
