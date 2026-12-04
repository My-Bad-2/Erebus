#include <cstdint>
#include <initializer_list>
#include <utility>

#include "drivers/acpi/table.hpp"
#include "ktest.hpp"

namespace kernel::testing {
namespace {
using drivers::acpi::entry_as;
using drivers::acpi::read_entry;
using drivers::acpi::SubtableView;

// The body of a MADT-like table, built out of (type, length) subtables.
struct Table {
  static constexpr std::size_t kCapacity = 256;

  std::array<std::byte, kCapacity> bytes{};
  std::size_t size = 0;

  constexpr Table(std::initializer_list<std::pair<std::uint8_t, std::uint8_t>> entries) noexcept {
    for (const auto [type, length] : entries) {
      const std::size_t room = std::max<std::size_t>(length, sizeof(acpi_entry_hdr));
      if (room > kCapacity - size) [[unlikely]] {
        break;
      }

      for (std::size_t i = 2; i < room; ++i) {
        bytes[size + i] = std::byte{0xEE};
      }

      bytes[size] = static_cast<std::byte>(type);
      bytes[size + 1] = static_cast<std::byte>(length);
      size += room;
    }
  }

  [[nodiscard]] SubtableView view(const std::size_t length) const& noexcept {
    return SubtableView{std::span{bytes}.first(std::min(length, kCapacity))};
  }

  [[nodiscard]] SubtableView view() const& noexcept { return view(size); }

  SubtableView view(std::size_t) const&& =
      delete ("Cannot borrow SubtableView from a temporary test Table");
  SubtableView view() const&& = delete ("Cannot borrow SubtableView from a temporary test Table");
};

// Whether walking `view` yields exactly the given subtable types.
[[nodiscard]] bool yields(const SubtableView view,
                          const std::initializer_list<std::uint8_t> types) noexcept {
  const std::uint8_t* next = types.begin();
  for (const acpi_entry_hdr* hdr : view) {
    if (next == types.end() || hdr->type != *next) {
      return false;
    }
    ++next;
  }

  return next == types.end();
}

static_assert(std::ranges::forward_range<SubtableView>);
static_assert(std::ranges::view<SubtableView>);
static_assert(std::ranges::borrowed_range<SubtableView>);
}  // namespace

KTEST(SubtableView, walks_well_formed_entries) {
  const Table table{{0, 8}, {1, 12}, {2, 10}};
  const auto view = table.view();

  KEXPECT(!view.empty());
  KEXPECT_EQ(view.front()->type, 0);
  KEXPECT(yields(view, {0, 1, 2}));

  const auto empty = table.view(0);
  KEXPECT(empty.empty());
  KEXPECT(yields(empty, {}));
}

KTEST(SubtableView, handles_default_and_null_views) {
  const SubtableView empty{};
  KEXPECT(empty.empty());
  KEXPECT(yields(empty, {}));

  const SubtableView null_view{nullptr, nullptr};
  KEXPECT(null_view.empty());
  KEXPECT(yields(null_view, {}));
}

KTEST(SubtableView, accepts_exact_header_sized_entries) {
  const Table table{{0, sizeof(acpi_entry_hdr)}, {1, 8}};
  KEXPECT(yields(table.view(), {0, 1}));
}

KTEST(SubtableView, stops_at_an_entry_running_past_the_end) {
  // The table claims to end in the middle of the second entry.
  const Table table{{0, 8}, {1, 12}};
  KEXPECT(yields(table.view(14), {0}));
}

// A length below the header size would loop forever or walk backwards.
KTEST(SubtableView, stops_at_a_length_shorter_than_the_header) {
  const Table zero{{0, 8}, {7, 0}, {1, 8}};
  KEXPECT(yields(zero.view(), {0}));

  const Table one{{0, 8}, {7, 1}, {1, 8}};
  KEXPECT(yields(one.view(), {0}));
}

KTEST(SubtableView, stops_at_a_truncated_header) {
  // One byte of the second header is inside the table, its length byte is not.
  const Table table{{0, 8}, {1, 8}};
  KEXPECT(yields(table.view(9), {0}));
}

KTEST(EntryAs, refuses_null_and_entries_shorter_than_the_struct) {
  constexpr auto full = static_cast<std::uint8_t>(sizeof(acpi_madt_ioapic));
  const Table table{{ACPI_MADT_ENTRY_TYPE_IOAPIC, full},
                    {ACPI_MADT_ENTRY_TYPE_IOAPIC, static_cast<std::uint8_t>(full - 1)}};
  const auto* first = reinterpret_cast<const acpi_entry_hdr*>(table.bytes.data());
  const auto* second = reinterpret_cast<const acpi_entry_hdr*>(table.bytes.data() + full);

  KEXPECT_EQ(entry_as<acpi_madt_ioapic>(nullptr), nullptr);
  KEXPECT_NE(entry_as<acpi_madt_ioapic>(first), nullptr);
  KEXPECT_EQ(entry_as<acpi_madt_ioapic>(second), nullptr);

  KEXPECT(!read_entry<acpi_madt_ioapic>(nullptr).has_value());
  KEXPECT(read_entry<acpi_madt_ioapic>(first).has_value());
  KEXPECT(!read_entry<acpi_madt_ioapic>(second).has_value());
}
}  // namespace kernel::testing
