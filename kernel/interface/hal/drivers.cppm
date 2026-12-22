module;

#include <uacpi/acpi.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>

#include <macros/bitfield.hpp>
#include <macros/static_call.hpp>

export module erebus.kernel:hal_drivers;

export import erebus.base;
import erebus.libc;
import std;
export import :base;
export import :hal_core;
export import :hal_cpu_io;
export import :hal_patch_irq;

export namespace kernel::drivers::acpi {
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

export namespace kernel::drivers::acpi {
class SubtableView : public std::ranges::view_interface<SubtableView> {
  const std::byte* m_begin{nullptr};
  const std::byte* m_end{nullptr};

  // Returns p if a complete, well-formed entry starts there; m_end otherwise.
  [[nodiscard]] static const std::byte* validate(const std::byte* p,
                                                 const std::byte* end) noexcept {
    if (!p || !end || p >= end) [[unlikely]] {
      return end;
    }

    auto remaining = static_cast<std::size_t>(end - p);
    if (remaining < sizeof(acpi_entry_hdr)) [[unlikely]] {
      return end;
    }

    acpi_entry_hdr hdr{};
    std::memcpy(&hdr, p, sizeof(hdr));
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
      std::memcpy(&hdr, m_current, sizeof(hdr));
      m_current = validate(m_current + hdr.length, m_end);
      return *this;
    }

    Iterator operator++(int) noexcept {
      Iterator tmp = *this;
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
  std::memcpy(&out, hdr, sizeof(T));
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
    Status st = uacpi_table_find_by_signature(Sig.c_str(), &out_table);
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
      std::size_t min_length = sizeof(T)) const noexcept {
    if (!m_table.hdr) [[unlikely]] {
      return std::unexpected(UACPI_STATUS_NOT_FOUND);
    }

    if (min_length < sizeof(acpi_sdt_hdr) || m_table.hdr->length < min_length) [[unlikely]] {
      return std::unexpected(UACPI_STATUS_INVALID_ARGUMENT);
    }

    T out{};
    auto copy_len = std::min(sizeof(T), static_cast<std::size_t>(m_table.hdr->length));
    std::memcpy(&out, m_table.hdr, copy_len);
    return out;
  }

  template <AcpiStruct T>
    requires(sizeof(T) >= sizeof(acpi_sdt_hdr) && alignof(T) == 1)
  [[nodiscard]] std::expected<SubtableView, Status> payload() const& noexcept {
    return as<T>().transform([this](const T*) {
      auto bytes = as_bytes();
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

export namespace kernel::drivers::acpi {
void early_initialize() noexcept;
}  // namespace kernel::drivers::acpi

export namespace kernel::drivers {
namespace detail {
struct ClockOps;
}

DECLARE_STATIC_CALL(std::uint64_t, clock_raw_ticks);
struct FrequencyScaler {
  std::uint64_t freq_hz{0};
  std::uint64_t ns_to_ticks_mult{0};  // (freq_hz << 32) / 1e9
  std::uint64_t ticks_to_ns_mult{0};  // (1e9 << 32) / freq_hz

  constexpr FrequencyScaler() noexcept = default;
  constexpr explicit FrequencyScaler(std::uint64_t hz) noexcept : freq_hz(hz) {
    constexpr std::uint128_t NS_PER_SEC = 1'000'000'000;
    ns_to_ticks_mult = static_cast<std::uint64_t>(
        ((static_cast<std::uint128_t>(hz) << 32) + NS_PER_SEC / 2) / NS_PER_SEC);
    ticks_to_ns_mult = hz != 0 ? static_cast<std::uint64_t>(((NS_PER_SEC << 32) + hz / 2) / hz) : 0;
  }

  [[nodiscard]] constexpr std::uint64_t ns_to_ticks(std::uint64_t ns) const noexcept {
    return static_cast<std::uint64_t>((static_cast<std::uint128_t>(ns) * ns_to_ticks_mult) >> 32);
  }

  [[nodiscard]] constexpr std::uint64_t ticks_to_ns(std::uint64_t ticks) const noexcept {
    return static_cast<std::uint64_t>((static_cast<std::uint128_t>(ticks) * ticks_to_ns_mult) >>
                                      32);
  }
};

enum class ClockBackend : std::uint8_t {
  InvariantTsc,  // RDTSC, at a constant rate on every CPU.
  Hpet,          // HPET main counter.
  AcpiPmTimer,   // ACPI PM timer: slow to read, and only 24 bits wide on older chipsets.
  None,          // Nothing usable was found; time does not advance.
};

class SystemClock {
  friend struct detail::ClockOps;

  static inline auto s_backend{ClockBackend::InvariantTsc};
  static inline auto s_calib_src{hw::timer::Source::None};
  static inline FrequencyScaler s_scaler{};
  static inline std::uint64_t s_boot_ticks{0};
  static inline std::uint64_t s_cached_apic_bus_hz{0};

  static inline hw::MmioResource s_hpet{};
  static inline std::uint64_t s_hpet_mask{~0ull};
  static inline bool s_hpet_64bit{true};
  static inline hw::PmioResource s_pm_timer{};
  static inline std::uint64_t s_pm_timer_mask{0};

  static inline std::uint64_t s_backend_mask{~0ull};
  static inline std::atomic<std::uint64_t> s_widened{0};

  [[nodiscard]] static std::uint64_t initialize_hpet() noexcept;
  [[nodiscard]] static bool initialize_pm_timer() noexcept;
  [[nodiscard]] static std::uint64_t read_hpet() noexcept;
  [[nodiscard]] static std::uint64_t read_pm_timer() noexcept;
  [[nodiscard]] static std::uint64_t widen(std::uint64_t raw) noexcept;
  static void use_backend(ClockBackend backend, std::uint64_t hz, hw::timer::Source source,
                          std::uint64_t mask) noexcept;

 public:
  [[nodiscard]] static ClockBackend backend() noexcept { return s_backend; }
  [[nodiscard]] static hw::timer::Source source() noexcept { return s_calib_src; }
  [[nodiscard]] static const FrequencyScaler& scaler() noexcept { return s_scaler; }

  [[nodiscard, gnu::always_inline]] static std::uint64_t raw_ticks() noexcept {
    return clock_raw_ticks();
  }

  [[nodiscard]] static std::uint64_t raw_to_ns(std::uint64_t ticks) noexcept {
    // A CPU whose TSC trails the BSP's by a few ticks must not see time before boot.
    auto elapsed = static_cast<std::int64_t>(ticks - s_boot_ticks);
    return s_scaler.ticks_to_ns(elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0);
  }

  [[nodiscard]] static klib::TimePoint now() noexcept {
    return klib::TimePoint{raw_to_ns(raw_ticks())};
  }

  [[nodiscard, gnu::always_inline]] static std::uint64_t cached_apic_bus_hz() noexcept {
    return s_cached_apic_bus_hz;
  }

  static void spin_wait(klib::Duration d) noexcept {
    if (d.to_ns() <= 0 || s_scaler.freq_hz == 0) {
      return;
    }

    std::uint64_t delta = s_scaler.ns_to_ticks(static_cast<std::uint64_t>(d.to_ns()));
    std::uint64_t start = raw_ticks();
    while (raw_ticks() - start < delta) {
      hw::cpu_relax();
    }
  }

  static void initialize() noexcept;
  static void patch_static_calls() noexcept;
};
}  // namespace kernel::drivers

export namespace kernel::hw::apic {
inline constexpr std::uint32_t IA32_APIC_BASE = 0x1B;

enum class Reg : std::uint32_t {
  Id = 0x0020,
  Version = 0x0030,
  Tpr = 0x0080,
  Ppr = 0x00A0,
  Eoi = 0x00B0,
  Ldr = 0x00D0,
  Dfr = 0x00E0,
  Svr = 0x00F0,
  Irr = 0x0200,  // Eight of them, 0x10 apart: vectors 32 n to 32 n + 31
  Esr = 0x0280,
  LvtCmci = 0x02F0,  // CMCI: Corrected Machine Check Interrupt
  IcrLow = 0x0300,
  IcrHigh = 0x0310,
  LvtTimer = 0x0320,
  LvtThermal = 0x0330,
  LvtPerf = 0x0340,
  LvtLint0 = 0x0350,
  LvtLint1 = 0x0360,
  LvtError = 0x0370,
  TimerInitCnt = 0x0380,
  TimerCurrCnt = 0x0390,
  TimerDivide = 0x03E0,
  AmdExtFeature = 0x0400,
  AmdExtControl = 0x0410,
  AmdExtLvtBase = 0x0500  // Base + (0x10 * index) up to 4
};

struct BaseMsrSchema {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr explicit BaseMsrSchema(std::uint64_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(bsp, 8)
  BF_BIT_RW(x2apic_enable, 10)
  BF_BIT_RW(global_enable, 11)
  BF_RW(std::uint64_t, base_address, 12, 40)
};

struct IdSchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IdSchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, xapic_id, 24, 8)
  BF_RW(std::uint32_t, x2apic_id, 0, 32)
};

struct VersionSchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit VersionSchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, version, 0, 8)
  BF_RW(std::uint8_t, max_lvt_entry, 16, 8)
  BF_BIT_RO(has_directed_eoi, 24)
  BF_BIT_RO(has_ext_apic_space, 31)
};

struct LdrSchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit LdrSchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint32_t, id, 0, 32)
};

struct DfrSchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit DfrSchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, model, 28, 4)  // 0xF = Flat, 0x0 = Cluster
};

struct SvrSchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit SvrSchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, vector, 0, 8)
  BF_BIT_RW(apic_enable, 8)
  BF_BIT_RW(eoi_suppress, 12)
};

struct LvtSchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit LvtSchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, vector, 0, 8)
  BF_RW(DeliveryMode, delivery_mode, 8, 3)
  BF_BIT_RO(delivery_status, 12)
  BF_RW(PinPolarity, polarity, 13, 1)
  BF_BIT_RO(remote_irr, 14)
  BF_RW(TriggerMode, trigger_mode, 15, 1)
  BF_BIT_RW(masked, 16)
  BF_RW(TimerMode, timer_mode, 17, 2)
};

struct IcrSchema {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr explicit IcrSchema(std::uint64_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, vector, 0, 8)
  BF_RW(DeliveryMode, delivery_mode, 8, 3)
  BF_RW(DestinationMode, dest_mode, 11, 1)
  BF_BIT_RO(delivery_status, 12)
  BF_BIT_RW(level_assert, 14)
  BF_RW(TriggerMode, trigger_mode, 15, 1)
  BF_RW(DestinationShorthand, shorthand, 18, 2)
  BF_RW(std::uint32_t, destination, 32, 32)
};

struct PrioritySchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit PrioritySchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, priority, 0, 8)
};

struct AmdExtFeatureSchema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit AmdExtFeatureSchema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_BIT_RO(ier_cap, 0)
  BF_BIT_RO(seoi_cap, 1)
  BF_BIT_RO(ext_apic_id_cap, 2)
  BF_RW(std::uint8_t, ext_lvt_count, 16, 8)
};

struct Raw32Schema {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit Raw32Schema(std::uint32_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint32_t, value, 0, 32)
};

class Lapic;
namespace detail {
struct LapicOps;
}

DECLARE_STATIC_CALL(void, lapic_eoi, const Lapic*);
DECLARE_STATIC_CALL(void, lapic_dispatch_icr, const Lapic*, IcrSchema);
DECLARE_STATIC_CALL(void, lapic_send_self_ipi, const Lapic*, std::uint8_t);
DECLARE_STATIC_CALL(void, lapic_set_timer, const Lapic*, std::uint64_t, std::uint64_t);
DECLARE_STATIC_CALL(void, lapic_stop_timer, const Lapic*);

class Lapic {
 public:
  struct Capabilities {
    bool has_x2apic = false;
    bool has_tsc_deadline = false;
    bool has_cmci = false;
    bool has_directed_eoi = false;
    bool has_amd_ext_apic = false;
    std::uint8_t max_lvt_entry = 0;
    std::uint8_t amd_ext_lvt_count = 0;
  };

 private:
  MmioResource m_mmio{};
  std::uint32_t m_cached_id{0};
  std::uint32_t m_logical_id{0};
  ApicMode m_mode{ApicMode::Disabled};
  Capabilities m_caps{};

  drivers::FrequencyScaler m_bus_scaler{};
  bool m_use_tsc_deadline{false};

  // Shared across SMP cores so APs do not repeat the software calibration loop.
  static inline std::atomic<std::uint64_t> s_calibrated_bus_hz{0};

  static constexpr std::uint32_t LAPIC_BASE_MSR = 0x800;
  static constexpr std::uint32_t TSC_DEADLINE_MSR = 0x6E0;
  static constexpr std::uint64_t MAX_TIMER_COUNT = 0xFFFF'FFFFull;

  [[nodiscard]] std::uint64_t calibrate_bus_frequency() const noexcept;

  friend struct detail::LapicOps;

  [[gnu::always_inline]] void dispatch_icr(IcrSchema icr) const noexcept {
    lapic_dispatch_icr(this, icr);
  }

 public:
  constexpr Lapic() noexcept = default;
  Lapic(const Lapic&) = delete ("Lapic cannot be copied");
  Lapic& operator=(const Lapic&) = delete ("Lapic cannot be copied");

  void initialize(memory::VirtualAddress mmio_base, bool prefer_x2apic = true) noexcept;

  [[nodiscard]] ApicMode mode() const noexcept { return m_mode; }
  [[nodiscard]] std::uint32_t id() const noexcept { return m_cached_id; }
  [[nodiscard]] std::uint32_t logical_id() const noexcept { return m_logical_id; }
  [[nodiscard]] const Capabilities& capabilities() const noexcept { return m_caps; }
  [[nodiscard]] static bool is_bsp() noexcept {
    return BaseMsrSchema{read::msr(IA32_APIC_BASE)}.get_bsp();
  }

  template <typename Schema>
  [[nodiscard]] Schema read(Reg reg) const noexcept {
    std::uint32_t offset = std::to_underlying(reg);
    if (m_mode == ApicMode::x2APIC) [[likely]] {
      return Schema{static_cast<std::uint32_t>(read::msr(LAPIC_BASE_MSR + (offset >> 4)))};
    }

    return Schema{m_mmio.read<std::uint32_t>(offset)};
  }

  template <typename Schema>
  void write(Reg reg, Schema val) const noexcept {
    std::uint32_t offset = std::to_underlying(reg);
    if (m_mode == ApicMode::x2APIC) [[likely]] {
      write::msr(LAPIC_BASE_MSR + (offset >> 4), val.raw());
    } else {
      m_mmio.write<std::uint32_t>(offset, val.raw());
    }
  }

  [[gnu::always_inline]] void eoi() const noexcept { lapic_eoi(this); }

  [[nodiscard]] bool is_requested(std::uint8_t vector) const noexcept {
    auto reg = static_cast<Reg>(std::to_underlying(Reg::Irr) + 0x10u * (vector / 32u));
    return ((read<Raw32Schema>(reg).raw() >> (vector % 32u)) & 1u) != 0;
  }

  void enable_directed_eoi(bool enable) const noexcept {
    if (m_caps.has_directed_eoi) {
      write(Reg::Svr, read<SvrSchema>(Reg::Svr).with_eoi_suppress(enable));
    }
  }

  void set_tpr(std::uint8_t priority) const noexcept {
    write(Reg::Tpr, PrioritySchema{}.with_priority(priority));
  }

  [[nodiscard]] std::uint8_t get_tpr() const noexcept {
    return read<PrioritySchema>(Reg::Tpr).get_priority();
  }

  [[nodiscard]] std::uint8_t get_ppr() const noexcept {
    return read<PrioritySchema>(Reg::Ppr).get_priority();
  }

  void configure_logical_destination(std::uint32_t logical_id,
                                     std::uint8_t flat_model = 0xF) const noexcept {
    if (m_mode == ApicMode::xAPIC) {
      write(Reg::Dfr, DfrSchema{}.with_model(flat_model));
      write(Reg::Ldr, LdrSchema{}.with_id(logical_id << 24));
    }

    // In x2APIC, LDR is hardwired based on CPU topology. DFR doesn't exist.
  }

  void configure_timer(std::uint8_t vector) const noexcept {
    if (m_use_tsc_deadline) {
      write(Reg::LvtTimer, LvtSchema{}.with_vector(vector).with_timer_mode(TimerMode::TscDeadline));

      // The LVT write and the deadline MSR aren't ordered, so without the fence the first deadline
      // could be armed under the old timer mode (Intel SDM, "TSC-Deadline Mode").
      asm volatile("mfence; lfence" ::: "memory");
      return;
    }

    write(Reg::TimerDivide, Raw32Schema{std::to_underlying(TimerDivide::Div1)});
    write(Reg::LvtTimer, LvtSchema{}.with_vector(vector).with_timer_mode(TimerMode::OneShot));
  }

  // Requires: configure_timer() ran, and delay_ns is at most max_timer_delay_ns().
  [[gnu::always_inline]] void set_timer(std::uint64_t now_raw,
                                        std::uint64_t delay_ns) const noexcept {
    lapic_set_timer(this, now_raw, delay_ns);
  }

  [[gnu::always_inline]] void stop_timer() const noexcept { lapic_stop_timer(this); }

  void disarm_timer() const noexcept {
    write(Reg::LvtTimer, read<LvtSchema>(Reg::LvtTimer).with_masked());
    stop_timer();
  }

  [[nodiscard, gnu::always_inline]] std::uint32_t get_timer_current_count() const noexcept {
    return read<Raw32Schema>(Reg::TimerCurrCnt).get_value();
  }

  [[nodiscard]] bool uses_tsc_deadline() const noexcept { return m_use_tsc_deadline; }
  [[nodiscard]] std::uint64_t timer_hz() const noexcept { return m_bus_scaler.freq_hz; }

  [[nodiscard]] std::uint64_t max_timer_delay_ns() const noexcept {
    if (m_use_tsc_deadline) {
      const auto& scaler = drivers::SystemClock::scaler();
      if (scaler.freq_hz == 0) {
        return 0;
      }

      auto ns = (static_cast<std::uint128_t>(1ull << 60) * 1'000'000'000) / scaler.freq_hz;
      return static_cast<std::uint64_t>(std::min<std::uint128_t>(ns, (~0ull) / 2));
    }

    return m_bus_scaler.freq_hz != 0 ? m_bus_scaler.ticks_to_ns(MAX_TIMER_COUNT) : 0;
  }

  void configure_nmi(Reg lint_reg = Reg::LvtLint1, PinPolarity polarity = PinPolarity::High,
                     bool masked = false) const noexcept {
    write(lint_reg, LvtSchema{}
                        .with_delivery_mode(DeliveryMode::NMI)
                        .with_polarity(polarity)
                        .with_trigger_mode(TriggerMode::Edge)
                        .with_masked(masked));
  }

  void configure_pmu(std::uint8_t vector, DeliveryMode delivery = DeliveryMode::Fixed,
                     bool masked = false) const noexcept {
    if (m_caps.max_lvt_entry >= 4) {
      write(Reg::LvtPerf,
            LvtSchema{}.with_vector(vector).with_delivery_mode(delivery).with_masked(masked));
    }
  }

  void configure_cmci(std::uint8_t vector, DeliveryMode delivery = DeliveryMode::Fixed,
                      bool masked = false) const noexcept {
    if (m_caps.has_cmci && m_caps.max_lvt_entry >= 6) {
      write(Reg::LvtCmci,
            LvtSchema{}.with_vector(vector).with_delivery_mode(delivery).with_masked(masked));
    }
  }

  void configure_amd_ext_lvt(std::uint8_t index, std::uint8_t vector,
                             DeliveryMode delivery = DeliveryMode::Fixed,
                             bool masked = false) const noexcept {
    if (!m_caps.has_amd_ext_apic || index >= m_caps.amd_ext_lvt_count) {
      return;
    }

    auto target_reg = static_cast<Reg>(std::to_underlying(Reg::AmdExtLvtBase) + (index * 0x10u));
    auto lvt = LvtSchema{}.with_vector(vector).with_delivery_mode(delivery).with_masked(masked);
    write(target_reg, lvt);
  }

  void send_ipi(std::uint32_t dest_id, std::uint8_t vector,
                DeliveryMode delivery = DeliveryMode::Fixed,
                DestinationMode dest_mode = DestinationMode::Physical) const noexcept {
    auto icr = IcrSchema{}
                   .with_vector(vector)
                   .with_delivery_mode(delivery)
                   .with_dest_mode(dest_mode)
                   .with_level_assert()
                   .with_destination(dest_id);
    dispatch_icr(icr);
  }

  void send_ipi(DestinationShorthand shorthand, std::uint8_t vector,
                DeliveryMode delivery = DeliveryMode::Fixed) const noexcept {
    auto icr = IcrSchema{}
                   .with_vector(vector)
                   .with_delivery_mode(delivery)
                   .with_level_assert()
                   .with_shorthand(shorthand);
    dispatch_icr(icr);
  }

  [[gnu::always_inline]] void send_self_ipi(std::uint8_t vector) const noexcept {
    lapic_send_self_ipi(this, vector);
  }

  void send_init(std::uint32_t dest_id) const noexcept {
    auto icr = IcrSchema{}
                   .with_delivery_mode(DeliveryMode::INIT)
                   .with_level_assert()
                   .with_trigger_mode(TriggerMode::Level)
                   .with_destination(dest_id);
    dispatch_icr(icr);
  }

  void send_sipi(std::uint32_t dest_id, std::uint8_t page_frame) const noexcept {
    auto icr = IcrSchema{}
                   .with_vector(page_frame)
                   .with_delivery_mode(DeliveryMode::StartUp)
                   .with_level_assert()
                   .with_destination(dest_id);
    dispatch_icr(icr);
  }
};
}  // namespace kernel::hw::apic