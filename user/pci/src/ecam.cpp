#include "pci/ecam.hpp"

#include <algorithm>

namespace user::pci {
namespace {
[[nodiscard]] constexpr std::uint64_t function_window_offset(std::uint8_t start_bus,
                                                             Bdf bdf) noexcept {
  return (std::uint64_t{static_cast<std::uint8_t>(bdf.bus - start_bus)} << 20) |
         (std::uint64_t{bdf.device & 0x1fu} << 15) | (std::uint64_t{bdf.function & 0x7u} << 12);
}

[[nodiscard]] constexpr bool window_order(const EcamSpace::MappedWindow& a,
                                          const EcamSpace::MappedWindow& b) noexcept {
  if (a.segment != b.segment) return a.segment < b.segment;
  if (a.start_bus != b.start_bus) return a.start_bus < b.start_bus;
  return a.offset < b.offset;
}
}  // namespace

EcamSpace::EcamSpace(EcamSpace&& other) noexcept : m_windows(std::move(other.m_windows)) {}

EcamSpace& EcamSpace::operator=(EcamSpace&& other) noexcept {
  if (this != &other) {
    unmap_all();
    m_windows = std::move(other.m_windows);
  }

  return *this;
}

EcamSpace::~EcamSpace() noexcept { unmap_all(); }

void EcamSpace::unmap_all() noexcept {
  for (const MappedWindow& w : m_windows.view()) {
    if (w.base != nullptr) {
      (void)sys::mem::unmap(w.base);
    }
  }

  m_windows.clear();
}

sys::Result<EcamSpace> EcamSpace::map_all(
    std::span<const sys::BootInfo::PciConfig> configs) noexcept {
  EcamSpace space{};
  if (!space.m_windows.reserve(configs.size())) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  for (const sys::BootInfo::PciConfig& cfg : configs) {
    if (cfg.mmio.is_null() || cfg.end_bus < cfg.start_bus || cfg.bytes < CONFIG_SPACE_BYTES ||
        !ulib::maths::is_aligned(cfg.offset, CONFIG_SPACE_BYTES) ||
        !ulib::maths::is_aligned(cfg.bytes, CONFIG_SPACE_BYTES)) [[unlikely]] {
      continue;
    }

    const std::uint64_t bus_span = static_cast<std::uint64_t>(cfg.end_bus - cfg.start_bus) + 1;
    const std::uint64_t max_window_bytes = bus_span << 20;
    if (cfg.offset >= max_window_bytes || cfg.bytes > max_window_bytes - cfg.offset) [[unlikely]] {
      continue;
    }

    const auto mapped = sys::dev::mmio_map(cfg.mmio, 0, cfg.bytes);
    if (!mapped) [[unlikely]] {
      return std::unexpected(mapped.error());
    }

    (void)space.m_windows.push_back(MappedWindow{
        .segment = cfg.segment,
        .start_bus = cfg.start_bus,
        .end_bus = cfg.end_bus,
        .offset = cfg.offset,
        .bytes = cfg.bytes,
        .base = static_cast<std::byte*>(*mapped),
    });
  }

  // Sort for deterministic scanning and fast binary-search lookup.
  auto view = space.m_windows.view();
  std::ranges::sort(view, window_order);

  for (std::size_t i = 1; i < view.size(); ++i) {
    const MappedWindow& prev = view[i - 1];
    const MappedWindow& curr = view[i];
    if (prev.segment != curr.segment || prev.end_bus < curr.start_bus) {
      continue;
    }

    // Same segment with overlapping bus ranges: verify physical ECAM bus offsets don't overlap.
    const auto prev_end = (std::uint64_t{prev.start_bus} << 20) + prev.offset + prev.bytes;
    const std::uint64_t curr_start = (std::uint64_t{curr.start_bus} << 20) + curr.offset;
    if (curr_start < prev_end) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }
  }

  return space;
}

volatile std::byte* EcamSpace::function_base(Bdf bdf) const noexcept {
  if (bdf.device >= 32 || bdf.function >= 8) [[unlikely]] {
    return nullptr;
  }

  const auto view = m_windows.view();
  if (view.empty()) [[unlikely]] {
    return nullptr;
  }

  // Narrow by segment first using lower_bound
  const auto first = std::ranges::lower_bound(view, bdf.segment, {}, &MappedWindow::segment);
  for (auto it = first; it != view.end() && it->segment == bdf.segment; ++it) {
    if (bdf.bus < it->start_bus || bdf.bus > it->end_bus) {
      continue;
    }

    const std::uint64_t rel = function_window_offset(it->start_bus, bdf);
    if (rel >= it->offset && (rel - it->offset) <= it->bytes - CONFIG_SPACE_BYTES) {
      return it->base + (rel - it->offset);
    }
  }

  return nullptr;
}
}  // namespace user::pci