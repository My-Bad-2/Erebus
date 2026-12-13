#include "pci/caps.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace user::pci {
namespace {
constexpr std::uint8_t STD_CAP_MIN = 0x40;
constexpr std::uint8_t STD_CAP_MAX = 0xFC;
constexpr std::size_t EXT_CAP_SLOTS = (CONFIG_SPACE_BYTES - reg::EXT_CAP_START) / 4;
constexpr std::size_t EXT_BITMAP_WORDS = (EXT_CAP_SLOTS + 63) / 64;

[[nodiscard]] sys::Result<void> parse_standard_caps(const EcamSpace& ecam, Bdf bdf,
                                                    std::uint8_t offset,
                                                    DeviceCapabilities& out) noexcept {
  // 48 possible 4-byte aligned slots in [0x40...0xFC] fit in a single u64 cycle-guard bitmap.
  std::uint64_t visited = 0;

  while (offset >= STD_CAP_MIN && offset <= STD_CAP_MAX) {
    offset &= 0xFC;
    const auto slot = static_cast<unsigned>((offset - STD_CAP_MIN) >> 2);
    const std::uint64_t bit = 1ul << slot;
    if ((visited & bit) != 0) {
      break;  // Cycle detected.
    }

    visited |= bit;

    const auto hdr = ecam.read<std::uint16_t>(bdf, offset);
    if (!hdr || *hdr == 0xFFFF) {
      break;
    }

    const auto id = static_cast<std::uint8_t>(*hdr & 0xFF);
    const auto next = static_cast<std::uint8_t>((*hdr >> 8) & 0xFC);

    switch (id) {
      case cap_id::PM: {
        const auto pmc = ecam.read<std::uint16_t>(bdf, offset + 2).value_or(0);
        out.pm = PmCap{
            .offset = offset,
            .version = static_cast<std::uint8_t>(pmc & 0x7),
            .d1_supported = (pmc & (1u << 9)) != 0,
            .d2_supported = (pmc & (1u << 10)) != 0,
            .pme_support = static_cast<std::uint8_t>((pmc >> 11) & 0x1F),
        };

        break;
      }

      case cap_id::MSI: {
        const auto ctrl = ecam.read<std::uint16_t>(bdf, offset + 2).value_or(0);
        const auto mnc = static_cast<std::uint8_t>((ctrl >> 1) & 0x7);
        // Encodings 6 and 7 are reserved per PCI Local Bus Spec; fail closed to 1 vector.
        const std::uint8_t max_vecs = mnc <= 5 ? static_cast<std::uint8_t>(1u << mnc) : 1;
        out.msi = MsiCap{
            .offset = offset,
            .is_64bit = (ctrl & (1u << 7)) != 0,
            .per_vector_masking = (ctrl & (1u << 8)) != 0,
            .max_vectors = max_vecs,
        };

        break;
      }

      case cap_id::VENDOR: {
        const std::uint8_t len = ecam.read<std::uint8_t>(bdf, offset + 2).value_or(0);
        if (len >= 3 && static_cast<std::uint16_t>(offset) + len <= 0x100u) {
          if (!out.vendor_caps.push_back(VendorCap{.offset = offset, .length = len})) [[unlikely]] {
            return std::unexpected(sys::Error::OutOfMemory);
          }
        }

        break;
      }

      case cap_id::PCIE: {
        const auto flags = ecam.read<std::uint16_t>(bdf, offset + 2).value_or(0);
        const std::uint8_t ver = static_cast<std::uint8_t>(flags & 0xF);
        const auto devcap =
            offset + 8u <= 0x100u ? ecam.read<std::uint32_t>(bdf, offset + 4).value_or(0) : 0;
        const auto lnkcap =
            offset + 16u <= 0x100u ? ecam.read<std::uint32_t>(bdf, offset + 12).value_or(0) : 0;
        const auto devcap2 = (ver >= 2 && offset + 40u <= 0x100u)
                                 ? ecam.read<std::uint32_t>(bdf, offset + 36).value_or(0)
                                 : 0;

        const auto mps_code = static_cast<std::uint8_t>(devcap & 0x7);
        const std::uint16_t mps =
            mps_code <= 5 ? static_cast<std::uint16_t>(128u << mps_code) : 128;

        out.pcie = PcieCap{
            .offset = offset,
            .version = ver,
            .port_type = static_cast<std::uint8_t>((flags >> 4) & 0xF),
            .flr_capable = (devcap & (1u << 28)) != 0,
            .ari_forwarding_supported = (devcap2 & (1u << 5)) != 0,
            .max_payload_bytes = mps,
            .max_link_speed = static_cast<std::uint8_t>(lnkcap & 0xF),
            .max_link_width = static_cast<std::uint8_t>((lnkcap >> 4) & 0x3F),
        };

        break;
      }

      case cap_id::MSIX: {
        if (offset + 12u <= 0x100u) {
          const auto ctrl = ecam.read<std::uint16_t>(bdf, offset + 2).value_or(0);
          const auto tbl = ecam.read<std::uint32_t>(bdf, offset + 4).value_or(0);
          const auto pba = ecam.read<std::uint32_t>(bdf, offset + 8).value_or(0);
          const auto table_bir = static_cast<std::uint8_t>(tbl & 0x7);
          const auto pba_bir = static_cast<std::uint8_t>(pba & 0x7);

          if (table_bir < 6 && pba_bir < 6) {
            out.msix = MsixCap{
                .offset = offset,
                .table_size = static_cast<std::uint16_t>((ctrl & 0x7FF) + 1),
                .table_bir = table_bir,
                .pba_bir = pba_bir,
                .table_offset = tbl & ~0x7u,
                .pba_offset = pba & ~0x7u,
            };
          }
        }

        break;
      }

      default:
        break;
    }

    if (next == 0) {
      break;
    }

    offset = next;
  }

  // Reject vendor capabilities that claim to overlap any other discovered standard capability.
  std::size_t vi = 0;
  while (vi < out.vendor_caps.size()) {
    const VendorCap vc = out.vendor_caps[vi];
    bool overlaps = false;
    for (std::uint16_t probe = vc.offset + 4u; probe < vc.offset + vc.length; probe += 4u) {
      const auto slot = static_cast<unsigned>((probe - STD_CAP_MIN) >> 2);
      if ((visited & (1ull << slot)) != 0) {
        overlaps = true;
        break;
      }
    }

    if (overlaps) {
      out.vendor_caps.swap_erase(out.vendor_caps.begin() + vi);
    } else {
      ++vi;
    }
  }

  return {};
}

void parse_extended_caps(const EcamSpace& ecam, Bdf bdf, DeviceCapabilities& out) noexcept {
  std::array<std::uint64_t, EXT_BITMAP_WORDS> visited{};
  std::uint16_t offset = reg::EXT_CAP_START;

  while (offset >= reg::EXT_CAP_START && offset <= CONFIG_SPACE_BYTES - sizeof(std::uint32_t)) {
    offset &= 0xFFC;
    const auto slot = static_cast<std::size_t>(offset - reg::EXT_CAP_START) >> 2;
    const std::uint64_t bit = 1ul << (slot & 63);
    if ((visited[slot >> 6] & bit) != 0) {
      break;  // Cycle detected
    }

    visited[slot >> 6] |= bit;

    const auto hdr = ecam.read<std::uint32_t>(bdf, offset);
    if (!hdr || *hdr == 0 || *hdr == 0xFFFFFFFF) {
      break;
    }

    const auto id = static_cast<std::uint16_t>(*hdr & 0xFFFF);
    const auto version = static_cast<std::uint8_t>((*hdr >> 16) & 0xF);
    const auto next = static_cast<std::uint16_t>((*hdr >> 20) & 0xFFC);

    switch (id) {
      case ext_cap_id::AER: {
        if (offset + 0x2Cu <= CONFIG_SPACE_BYTES) {
          out.aer = AerCap{
              .offset = offset,
              .version = version,
          };
        }

        break;
      }

      case ext_cap_id::ACS: {
        if (offset + 0x08u <= CONFIG_SPACE_BYTES) {
          const auto cap = ecam.read<std::uint16_t>(bdf, offset + 4).value_or(0);
          out.acs = AcsCap{
              .offset = offset,
              .capability = cap,
          };
        }

        break;
      }

      case ext_cap_id::ARI: {
        if (offset + 0x08u <= CONFIG_SPACE_BYTES) {
          const auto cap = ecam.read<std::uint16_t>(bdf, offset + 4).value_or(0);
          out.ari = AriCap{
              .offset = offset,
              .next_function = static_cast<std::uint8_t>(cap >> 8),
          };
        }

        break;
      }

      case ext_cap_id::ATS: {
        if (offset + 0x08u <= CONFIG_SPACE_BYTES) {
          const auto cap = ecam.read<std::uint16_t>(bdf, offset + 4).value_or(0);
          out.ats = AtsCap{
              .offset = offset,
              .queue_depth = static_cast<std::uint8_t>(cap & 0x1F),
              .page_aligned_request = (cap & (1u << 5)) != 0,
          };
        }

        break;
      }

      case ext_cap_id::SRIOV: {
        if (offset + 0x40u <= CONFIG_SPACE_BYTES) {
          const auto init_vfs = ecam.read<std::uint16_t>(bdf, offset + 0x0C).value_or(0);
          const auto total_vfs = ecam.read<std::uint16_t>(bdf, offset + 0x0E).value_or(0);
          const auto vf_off = ecam.read<std::uint16_t>(bdf, offset + 0x14).value_or(0);
          const auto vf_stride = ecam.read<std::uint16_t>(bdf, offset + 0x16).value_or(0);
          const auto vf_dev = ecam.read<std::uint16_t>(bdf, offset + 0x1A).value_or(0);
          out.sriov = SriovCap{
              .offset = offset,
              .initial_vfs = init_vfs,
              .total_vfs = total_vfs,
              .vf_offset = vf_off,
              .vf_stride = vf_stride,
              .vf_device_id = vf_dev,
          };
        }

        break;
      }

      case ext_cap_id::PRI: {
        // PRI Capacity Register sits at +0x08; +0x0C is the Outstanding Request Allocation.
        if (offset + 0x10u <= CONFIG_SPACE_BYTES) {
          const auto max_req = ecam.read<std::uint32_t>(bdf, offset + 0x08).value_or(0);
          out.pri = PriCap{
              .offset = offset,
              .max_requests = max_req,
          };
        }

        break;
      }

      case ext_cap_id::PASID: {
        if (offset + 0x08u <= CONFIG_SPACE_BYTES) {
          const auto cap = ecam.read<std::uint16_t>(bdf, offset + 4).value_or(0);
          out.pasid = PasidCap{
              .offset = offset,
              .max_pasid_width = static_cast<std::uint8_t>((cap >> 8) & 0x1F),
              .exec_permission = (cap & (1u << 1)) != 0,
              .privileged_mode = (cap & (1u << 2)) != 0,
          };
        }

        break;
      }

      default:
        break;
    }

    if (next == 0) {
      break;
    }

    offset = next;
  }
}
}  // namespace

sys::Result<DeviceCapabilities> DeviceCapabilities::parse(const EcamSpace& ecam, Bdf bdf,
                                                          std::uint8_t cap_ptr) noexcept {
  DeviceCapabilities caps{};
  if (cap_ptr >= STD_CAP_MIN) {
    auto res = parse_standard_caps(ecam, bdf, cap_ptr, caps);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }
  }

  // Only PCIe devices have valid extended configuration space at 0x100...0xFFF.
  if (caps.pcie.present()) {
    parse_extended_caps(ecam, bdf, caps);
  }

  return caps;
}
}  // namespace user::pci