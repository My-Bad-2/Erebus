#pragma once

#include <string.h>
#include <uacpi/acpi.h>
#include <uacpi/tables.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <ranges>
#include <utility>

#include "parser.hpp"

namespace kernel::drivers::acpi {
class SubtableView : public std::ranges::view_interface<SubtableView> {
  const std::byte* m_begin{nullptr};
  const std::byte* m_end{nullptr};

  // Returns p if a complete, well-formed entry starts there; m_end otherwise.
  [[nodiscard]] static const std::byte* validate(const std::byte* p,
                                                 const std::byte* end) noexcept {
    if (!p || !end || p >= end) [[unlikely]] {
      return end;
    }

    const auto remaining = static_cast<std::size_t>(end - p);
    if (remaining < sizeof(acpi_entry_hdr)) [[unlikely]] {
      return end;
    }

    acpi_entry_hdr hdr{};
    klib::memcpy(&hdr, p, sizeof(hdr));
    if (hdr.length < sizeof(acpi_entry_hdr) || hdr.length > remaining) [[unlikely]] {
      return end;
    }

    return p;
  }

 public:
  class Iterator {
    const std::byte* m_current{nullptr};
    const std::byte* m_end{nullptr};

   public:
    using iterator_category = std::forward_iterator_tag;
    using iterator_concept = std::forward_iterator_tag;
    using value_type = const acpi_entry_hdr*;
    using difference_type = std::ptrdiff_t;

    Iterator() noexcept = default;
    Iterator(const std::byte* curr, const std::byte* end) noexcept : m_current(curr), m_end(end) {}

    [[nodiscard]] value_type operator*() const noexcept {
      return reinterpret_cast<value_type>(m_current);
    }

    Iterator& operator++() noexcept {
      acpi_entry_hdr hdr{};
      klib::memcpy(&hdr, m_current, sizeof(hdr));
      m_current = validate(m_current + hdr.length, m_end);
      return *this;
    }

    Iterator operator++(int) noexcept {
      const Iterator tmp = *this;
      ++*this;
      return tmp;
    }

    [[nodiscard]] bool operator==(const Iterator& other) const noexcept {
      return m_current == other.m_current;
    }

    [[nodiscard]] bool operator==(std::default_sentinel_t) const noexcept {
      return m_current == m_end;
    }
  };

  SubtableView() noexcept = default;

  explicit SubtableView(std::span<const std::byte> bytes) noexcept
      : m_begin(bytes.data()), m_end(bytes.data() + bytes.size()) {}

  SubtableView(const std::byte* begin, const std::byte* end) noexcept
      : m_begin(begin), m_end(begin && end && begin <= end ? end : begin) {}

  [[nodiscard]] Iterator begin() const noexcept { return {validate(m_begin, m_end), m_end}; }
  [[nodiscard]] static constexpr std::default_sentinel_t end() noexcept {
    return std::default_sentinel;
  }
};

template <AcpiStruct T>
  requires(alignof(T) == 1)
[[nodiscard]] const T* entry_as(const acpi_entry_hdr* hdr) noexcept {
  if (!hdr || hdr->length < sizeof(T)) [[unlikely]] {
    return nullptr;
  }

  return reinterpret_cast<const T*>(hdr);
}

template <AcpiStruct T>
[[nodiscard]] std::optional<T> read_entry(const acpi_entry_hdr* hdr) noexcept {
  if (!hdr || hdr->length < sizeof(T)) [[unlikely]] {
    return std::nullopt;
  }

  T out{};
  klib::memcpy(&out, hdr, sizeof(T));
  return out;
}

class Table {
  // Held by value: uACPI fills a handle struct whose address must outlive find().
  uacpi_table m_table{};

  explicit Table(const uacpi_table& tbl) noexcept : m_table(tbl) {}

  void release() noexcept {
    if (m_table.hdr) {
      uacpi_table_unref(&m_table);
      m_table = {};
    }
  }

 public:
  Table() noexcept = default;
  ~Table() noexcept { release(); }

  Table(const Table&) = delete ("ACPI Table owns a uACPI refcount; move instead of copying");
  Table& operator=(const Table&) =
      delete ("ACPI Table owns a uACPI refcount; move instead of copying");

  Table(Table&& other) noexcept : m_table(std::exchange(other.m_table, uacpi_table{})) {}

  Table& operator=(Table&& other) noexcept {
    if (this != &other) {
      release();
      m_table = std::exchange(other.m_table, uacpi_table{});
    }

    return *this;
  }

  template <Signature Sig>
  [[nodiscard]] static std::expected<Table, Status> find() noexcept {
    uacpi_table out_table{};
    const Status st = uacpi_table_find_by_signature(Sig.c_str(), &out_table);
    if (st != UACPI_STATUS_OK) [[unlikely]] {
      return std::unexpected(st);
    }

    if (!out_table.hdr || out_table.hdr->length < sizeof(acpi_sdt_hdr)) [[unlikely]] {
      uacpi_table_unref(&out_table);
      return std::unexpected(UACPI_STATUS_INVALID_ARGUMENT);
    }

    return Table{out_table};
  }

  [[nodiscard]] explicit operator bool() const noexcept { return m_table.hdr != nullptr; }
  void reset() noexcept { release(); }

  [[nodiscard]] std::uint32_t length() const noexcept {
    return m_table.hdr ? m_table.hdr->length : 0;
  }

  [[nodiscard]] std::uint8_t revision() const noexcept {
    return m_table.hdr ? m_table.hdr->revision : 0;
  }

  [[nodiscard]] const acpi_sdt_hdr* header() const& noexcept { return m_table.hdr; }
  const acpi_sdt_hdr* header() const&& =
      delete ("Cannot borrow header pointer from a temporary ACPI Table");

  [[nodiscard]] std::span<const std::byte> as_bytes() const& noexcept {
    if (!m_table.hdr) [[unlikely]] {
      return {};
    }

    return {reinterpret_cast<const std::byte*>(m_table.hdr), m_table.hdr->length};
  }

  std::span<const std::byte> as_bytes() const&& =
      delete ("Cannot borrow a byte span from a temporary ACPI Table");

  template <AcpiStruct T>
    requires(sizeof(T) >= sizeof(acpi_sdt_hdr) && alignof(T) == 1)
  [[nodiscard]] std::expected<const T*, Status> as() const& noexcept {
    if (!m_table.hdr) [[unlikely]] {
      return std::unexpected(UACPI_STATUS_NOT_FOUND);
    }

    if (m_table.hdr->length < sizeof(T)) [[unlikely]] {
      return std::unexpected(UACPI_STATUS_INVALID_ARGUMENT);
    }

    return reinterpret_cast<const T*>(m_table.hdr);
  }

  template <AcpiStruct T>
  std::expected<const T*, Status> as() const&& =
      delete ("Cannot borrow table pointer from a temporary ACPI Table");

  template <AcpiStruct T>
    requires(sizeof(T) >= sizeof(acpi_sdt_hdr))
  [[nodiscard]] std::expected<T, Status> read_partial(
      const std::size_t min_length = sizeof(T)) const noexcept {
    if (!m_table.hdr) [[unlikely]] {
      return std::unexpected(UACPI_STATUS_NOT_FOUND);
    }

    if (min_length < sizeof(acpi_sdt_hdr) || m_table.hdr->length < min_length) [[unlikely]] {
      return std::unexpected(UACPI_STATUS_INVALID_ARGUMENT);
    }

    T out{};
    const auto copy_len = std::min(sizeof(T), static_cast<std::size_t>(m_table.hdr->length));
    klib::memcpy(&out, m_table.hdr, copy_len);
    return out;
  }

  template <AcpiStruct T>
    requires(sizeof(T) >= sizeof(acpi_sdt_hdr) && alignof(T) == 1)
  [[nodiscard]] std::expected<SubtableView, Status> payload() const& noexcept {
    return as<T>().transform([this](const T*) {
      const auto bytes = as_bytes();
      return SubtableView{bytes.subspan(sizeof(T))};
    });
  }

  template <AcpiStruct T>
  std::expected<SubtableView, Status> payload() const&& =
      delete ("Cannot borrow SubtableView from a temporary ACPI Table");
};
}  // namespace kernel::drivers::acpi

template <>
inline constexpr bool std::ranges::enable_borrowed_range<kernel::drivers::acpi::SubtableView> =
    true;