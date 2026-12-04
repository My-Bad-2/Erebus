#pragma once

#include <uacpi/status.h>

#include <cstddef>
#include <type_traits>

namespace kernel::drivers::acpi {
using Status = uacpi_status;

template <typename T>
concept AcpiStruct = std::is_class_v<T> && std::same_as<T, std::remove_cv_t<T>> &&
                     std::is_standard_layout_v<T> && std::is_trivially_copyable_v<T>;

namespace detail {
[[noreturn]] void invalid_acpi_signature() noexcept;
}

struct Signature {
  char data[5]{};

  consteval Signature(const char (&s)[5]) noexcept {
    for (std::size_t i = 0; i < 4; ++i) {
      if (s[i] == '\0') {
        detail::invalid_acpi_signature();
      }

      data[i] = s[i];
    }

    data[4] = '\0';
  }

  template <std::size_t N>
  consteval Signature(const char (&)[N]) = delete ("ACPI signature must be exactly 4 characters");

  [[nodiscard]] constexpr const char* c_str() const noexcept { return data; }
  [[nodiscard]] constexpr bool operator==(const Signature&) const noexcept = default;
};
}  // namespace kernel::drivers::acpi
