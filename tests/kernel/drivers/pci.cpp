// What user space gets of PCI configuration space: the ECAM windows, cut around the functions the
// kernel keeps. QEMU has a single window and, at most, one kept function, so the cutting is
// checked here on windows and functions made up for it, past what any one machine would have.
#include "drivers/pci.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

#include "ktest.hpp"

namespace kernel::testing {
namespace {
namespace pci = drivers::pci;
using memory::PhysicalAddress;

constexpr std::size_t BUS_BYTES = std::size_t{1} << 20;
constexpr std::size_t FUNCTION_BYTES = 4096;

[[nodiscard]] constexpr std::size_t offset_of(const unsigned bus, const unsigned device,
                                              const unsigned function) noexcept {
  return (std::size_t{bus} << 20) | (std::size_t{device} << 15) | (std::size_t{function} << 12);
}
}  // namespace

// Any number of windows, each whole when the kernel keeps nothing in it, in the order they came.
KTEST(PciConfig, every_window_is_handed_out_whole_when_nothing_is_kept) {
  constexpr std::size_t WINDOWS = 24;
  std::array<pci::EcamWindow, WINDOWS> windows{};
  for (std::size_t i = 0; i < WINDOWS; ++i) {
    windows[i] = pci::EcamWindow{.base = PhysicalAddress{0x1'0000'0000 + i * 0x1000'0000},
                                 .segment = static_cast<std::uint16_t>(i),
                                 .start_bus = static_cast<std::uint8_t>(i),
                                 .end_bus = static_cast<std::uint8_t>(i + 1)};
  }

  std::array<pci::ConfigPiece, WINDOWS> pieces{};
  KREQUIRE_EQ(pci::cut_config(windows, {}, pieces), WINDOWS);
  for (std::size_t i = 0; i < WINDOWS; ++i) {
    KEXPECT(pieces[i].base == windows[i].base);
    KEXPECT_EQ(pieces[i].offset, 0u);
    KEXPECT_EQ(pieces[i].bytes, 2 * BUS_BYTES);
    KEXPECT_EQ(pieces[i].segment, windows[i].segment);
    KEXPECT_EQ(pieces[i].start_bus, windows[i].start_bus);
    KEXPECT_EQ(pieces[i].end_bus, windows[i].end_bus);
  }

  // Fewer places than pieces: as many as fit, and the count of all of them.
  std::array<pci::ConfigPiece, 3> few{};
  KEXPECT_EQ(pci::cut_config(windows, {}, few), WINDOWS);
  KEXPECT(few[2].base == windows[2].base);
  KEXPECT_EQ(pci::cut_config(windows, {}, {}), WINDOWS);
}

// A kept function's 4 KiB are left out, and nothing else: none at the start or the end of the
// window, two side by side, one kept twice, and ones on no bus of the window change nothing.
KTEST(PciConfig, a_kept_function_is_cut_out_and_nothing_else) {
  const std::array<pci::EcamWindow, 1> windows{pci::EcamWindow{
      .base = PhysicalAddress{0xB000'0000}, .segment = 0, .start_bus = 0, .end_bus = 1}};
  const std::array<pci::Address, 7> kept{
      pci::Address{.segment = 0, .bus = 0, .device = 0, .function = 0},
      pci::Address{.segment = 0, .bus = 0, .device = 1, .function = 0},
      pci::Address{.segment = 0, .bus = 0, .device = 1, .function = 1},
      pci::Address{.segment = 0, .bus = 1, .device = 31, .function = 7},
      pci::Address{.segment = 0, .bus = 0, .device = 1, .function = 0},
      pci::Address{.segment = 1, .bus = 0, .device = 2, .function = 0},
      pci::Address{.segment = 0, .bus = 5, .device = 2, .function = 0},
  };

  std::array<pci::ConfigPiece, 8> pieces{};
  KREQUIRE_EQ(pci::cut_config(windows, kept, pieces), 2u);

  KEXPECT_EQ(pieces[0].offset, offset_of(0, 0, 1));
  KEXPECT_EQ(pieces[0].bytes, offset_of(0, 1, 0) - offset_of(0, 0, 1));
  KEXPECT(pieces[0].base == PhysicalAddress{0xB000'0000 + offset_of(0, 0, 1)});

  KEXPECT_EQ(pieces[1].offset, offset_of(0, 1, 2));
  KEXPECT_EQ(pieces[1].bytes, offset_of(1, 31, 7) - offset_of(0, 1, 2));
  KEXPECT_EQ(pieces[1].offset + pieces[1].bytes + FUNCTION_BYTES, 2 * BUS_BYTES);
}

// A window the kernel keeps every function of leaves nothing, and one that runs backwards is not
// a window.
KTEST(PciConfig, nothing_is_left_of_a_window_kept_whole) {
  const std::array<pci::EcamWindow, 2> windows{
      pci::EcamWindow{
          .base = PhysicalAddress{0xE000'0000}, .segment = 2, .start_bus = 7, .end_bus = 7},
      pci::EcamWindow{
          .base = PhysicalAddress{0xF000'0000}, .segment = 3, .start_bus = 9, .end_bus = 8},
  };

  std::array<pci::Address, 256> kept{};
  for (unsigned device = 0; device < 32; ++device) {
    for (unsigned function = 0; function < 8; ++function) {
      kept[device * 8 + function] = pci::Address{.segment = 2,
                                                 .bus = 7,
                                                 .device = static_cast<std::uint8_t>(device),
                                                 .function = static_cast<std::uint8_t>(function)};
    }
  }

  KEXPECT_EQ(pci::cut_config(windows, kept, {}), 0u);
}
}  // namespace kernel::testing
