#include "bar.hpp"

#include <cstdint>
#include <maths.hpp>

namespace user::pci {
namespace {
constexpr std::uint8_t CLASS_BRIDGE = 0x06;
constexpr std::uint8_t SUBCLASS_HOST_BRIDGE = 0x00;

[[nodiscard]] constexpr std::uint16_t bar_offset(std::size_t index) noexcept {
  return static_cast<std::uint16_t>(reg::BAR0 + index * sizeof(std::uint32_t));
}
}  // namespace

sys::Result<BarSet> BarSet::probe(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                                  std::uint8_t class_code, std::uint8_t subclass) noexcept {
  BarSet result{};

  // Never probe Host Bridges (probing can hang on some chipsets) or CardBus bridges.
  if ((class_code == CLASS_BRIDGE && subclass == SUBCLASS_HOST_BRIDGE) ||
      kind == HeaderKind::CardBusBridge) {
    return result;
  }

  const std::size_t count = kind == HeaderKind::Endpoint ? 6 : 2;
  const auto saved_cmd_raw = ecam.read<std::uint16_t>(bdf, reg::COMMAND);
  if (!saved_cmd_raw) [[unlikely]] {
    return std::unexpected(saved_cmd_raw.error());
  }

  // Disable I/O & Memory decode while writing all-1s size-probe patterns to BARs.
  const CommandReg probe_cmd =
      CommandReg{*saved_cmd_raw}.without_io_space().without_memory_space().with_interrupt_disable();

  const auto res = ecam.write<std::uint16_t>(bdf, reg::COMMAND, probe_cmd.raw());
  if (!res) [[unlikely]] {
    return std::unexpected(res.error());
  }

  for (std::size_t i = 0; i < count; ++i) {
    const std::uint16_t off = bar_offset(i);
    const auto lo_res = ecam.read<std::uint32_t>(bdf, off);
    if (!lo_res) {
      break;
    }

    const std::uint32_t lo = *lo_res;
    if ((lo & 0x1) != 0) {
      // I/O Space BAR.
      (void)ecam.write<std::uint32_t>(bdf, off, 0xFFFFFFFF);
      const std::uint32_t mask_raw = ecam.read<std::uint32_t>(bdf, off).value_or(0);
      (void)ecam.write<std::uint32_t>(bdf, off, lo);

      // Mask off the low 2 attribute bits; handle 16-bit I/O decoders (upper 16 bits zero).
      std::uint32_t mask = mask_raw & ~0x3u;
      if ((mask & 0xFFFF0000) == 0) {
        mask |= 0xFFFF0000;
      }

      const std::uint32_t size = ~mask + 1;
      if (mask != 0 && mask != 0xFFFFFFFF && size != 0 && ulib::maths::is_pow2(size)) {
        result.bars[i] = BarInfo{
            .base = lo & ~0x3u,
            .size = size,
            .present = true,
            .is_io = true,
            .is_64bit = false,
            .prefetchable = false,
        };
      }

      continue;
    }

    // Memory Space BAR.
    const auto mem_type = static_cast<std::uint8_t>((lo >> 1) & 0x3);
    const bool prefetch = (lo & 0x8) != 0;

    if (mem_type == 0x2) {
      // 64-bit Memory BAR consumes slots i and i + 1.
      if (i + 1 >= count) {
        continue;
      }

      const std::uint16_t off_hi = bar_offset(i + 1);
      const std::uint32_t hi = ecam.read<std::uint32_t>(bdf, off_hi).value_or(0);

      (void)ecam.write<std::uint32_t>(bdf, off, 0xFFFF'FFFFu);
      (void)ecam.write<std::uint32_t>(bdf, off_hi, 0xFFFF'FFFFu);
      const std::uint32_t mask_lo = ecam.read<std::uint32_t>(bdf, off).value_or(0);
      const std::uint32_t mask_hi = ecam.read<std::uint32_t>(bdf, off_hi).value_or(0);
      (void)ecam.write<std::uint32_t>(bdf, off, lo);
      (void)ecam.write<std::uint32_t>(bdf, off_hi, hi);

      std::uint64_t full_mask =
          (std::uint64_t{mask_hi} << 32) | static_cast<std::uint64_t>(mask_lo & ~0xFu);
      const std::uint64_t size = ~full_mask + 1;
      if (full_mask != 0 && full_mask != ~0ul && size != 0 && ulib::maths::is_pow2(size)) {
        std::uint64_t base = (std::uint64_t{hi} << 32) | static_cast<std::uint64_t>(lo & ~0xFu);
        result.bars[i] = BarInfo{
            .base = base,
            .size = size,
            .present = true,
            .is_io = false,
            .is_64bit = true,
            .prefetchable = prefetch,
        };
      }

      ++i;  // Skip upper-half slot.
    } else if (mem_type == 0x0) {
      // 32-bit Memory BAR.
      (void)ecam.write<std::uint32_t>(bdf, off, 0xFFFFFFFF);
      const std::uint32_t mask_raw = ecam.read<std::uint32_t>(bdf, off).value_or(0);
      (void)ecam.write<std::uint32_t>(bdf, off, lo);

      const std::uint32_t mask = mask_raw & ~0xFu;
      const std::uint32_t size = ~mask + 1;
      if (mask != 0 && mask != 0xFFFFFFFF && size != 0 && ulib::maths::is_pow2(size)) {
        result.bars[i] = BarInfo{
            .base = lo & ~0xFu,
            .size = size,
            .present = true,
            .is_io = false,
            .is_64bit = false,
            .prefetchable = prefetch,
        };
      }
    }
  }

  // Always restore original PCI_COMMAND.
  (void)ecam.write<std::uint16_t>(bdf, reg::COMMAND, *saved_cmd_raw);
  return result;
}
}  // namespace user::pci