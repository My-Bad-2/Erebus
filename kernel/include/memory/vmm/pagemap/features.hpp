#pragma once

#include <cstdint>

namespace kernel::memory::vmm {
struct PagingFeatures {
  bool nx{false};       // No-execute bit (EFER.NXE).
  bool pge{false};      // Global pages (CR4.PGE).
  bool pcid{false};     // Process-context identifiers (CR4.PCIDE).
  bool invpcid{false};  // The INVPCID instruction.
  bool invlpgb{false};  // AMD's broadcast INVLPGB/TLBSYNC.
  bool huge_1g{false};  // 1 GiB pages.
  bool smep{false};
  bool smap{false};
  bool umip{false};
  bool pke{false};
  bool tce{false};  // AMD translation cache extension.

  std::uintptr_t lower_half_end{std::uintptr_t{1} << 47};
  std::uint64_t nx_mask{0};            // Precomputed bit 63 when EFER.NXE is active.
  std::uint16_t invlpgb_max_count{0};  // Largest extra-page count one INVLPGB accepts.
  std::uint8_t levels{4};              // Paging depth: 4, or 5 with LA57.
  std::uint8_t pkey_mask{0};           // 0xF when PKU is active, else 0.
};

inline PagingFeatures g_paging_features{};
}  // namespace kernel::memory::vmm
