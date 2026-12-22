module;

#include <cpuid.h>

#include <macros/assert.hpp>
#include <macros/bitfield.hpp>

export module erebus.kernel:hal_cpu_io;

export import erebus.base;
import std;
export import :base;

export namespace kernel::drivers::pci {
struct Address {
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  std::uint8_t device{0};    // 0-31.
  std::uint8_t function{0};  // 0-7.

  [[nodiscard]] constexpr std::uint16_t requester_id() const noexcept {
    return static_cast<std::uint16_t>((bus << 8) | (device << 3) | function);
  }

  [[nodiscard]] static constexpr Address from_requester_id(std::uint16_t segment,
                                                           std::uint16_t rid) noexcept {
    return Address{
        .segment = segment,
        .bus = static_cast<std::uint8_t>(rid >> 8),
        .device = static_cast<std::uint8_t>((rid >> 3) & 0x1F),
        .function = static_cast<std::uint8_t>(rid & 0x7),
    };
  }

  [[nodiscard]] friend constexpr bool operator==(Address, Address) noexcept = default;
};

// Requires: the VMM works and the ACPI tables are loaded. Called once, by the BSP.
void initialize() noexcept;

template <typename T>
[[nodiscard]] std::expected<T, Error> read(Address function, std::uint16_t offset) noexcept;

template <typename T>
[[nodiscard]] std::expected<void, Error> write(Address function, std::uint16_t offset,
                                               T value) noexcept;

[[nodiscard]] std::expected<std::uint8_t, Error> find_capability(Address function,
                                                                 std::uint8_t cap_id) noexcept;
[[nodiscard]] std::expected<std::uint16_t, Error> find_ext_capability(
    Address function, std::uint16_t ext_cap_id) noexcept;

// Requires: before user_config() is first called; by the BSP.
[[nodiscard]] std::expected<void, Error> reserve(Address function) noexcept;

struct EcamWindow {
  memory::PhysicalAddress base;
  std::uint16_t segment;
  std::uint8_t start_bus;
  std::uint8_t end_bus;
};

struct ConfigPiece {
  memory::PhysicalAddress base;  // Of the piece. Page aligned.
  std::size_t bytes;             // A multiple of 4 KiB.
  std::size_t offset;            // Where the piece starts in its window.
  std::uint16_t segment;         // Of the window.
  std::uint8_t start_bus;        // The window's first bus, which offsets count from.
  std::uint8_t end_bus;          // The window's last bus.
};

[[nodiscard]] std::size_t cut_config(std::span<const EcamWindow> windows,
                                     std::span<const Address> kept,
                                     std::span<ConfigPiece> out) noexcept;

[[nodiscard]] std::size_t user_config(std::span<ConfigPiece> out) noexcept;
}  // namespace kernel::drivers::pci

export namespace kernel::hw {
enum class IoType : std::uint8_t {
  PMIO,  // Port-Mapped I/O
  MMIO   // Memory-Mapped I/O
};

template <typename T>
concept PmioWidth =
    klib::maths::UnsignedInt<T> && (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4);

template <typename T>
concept MmioWidth = klib::maths::UnsignedInt<T> &&
                    (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);

namespace pmio {
template <PmioWidth T>
[[nodiscard, gnu::always_inline]] T read(std::uint16_t port) noexcept {
  T ret;
  if constexpr (sizeof(T) == 1) {
    asm volatile("inb %w1, %0" : "=a"(ret) : "Nd"(port) : "memory");
  } else if constexpr (sizeof(T) == 2) {
    asm volatile("inw %w1, %0" : "=a"(ret) : "Nd"(port) : "memory");
  } else {
    asm volatile("inl %w1, %0" : "=a"(ret) : "Nd"(port) : "memory");
  }

  return ret;
}

template <PmioWidth T>
[[gnu::always_inline]] void write(std::uint16_t port, T val) noexcept {
  if constexpr (sizeof(T) == 1) {
    asm volatile("outb %0, %w1" : : "a"(val), "Nd"(port) : "memory");
  } else if constexpr (sizeof(T) == 2) {
    asm volatile("outw %0, %w1" : : "a"(val), "Nd"(port) : "memory");
  } else {
    asm volatile("outl %0, %w1" : : "a"(val), "Nd"(port) : "memory");
  }
}

[[gnu::always_inline]] inline void io_wait() noexcept {
  asm volatile("outb %%al, $0x80" : : "a"(std::uint8_t{0}) : "memory");
}
}  // namespace pmio

namespace mmio {
template <MmioWidth T>
[[nodiscard, gnu::always_inline]] T read(std::uintptr_t addr) noexcept {
  T val;
  asm volatile("mov %1, %0"
               : "=r"(val)
               : "m"(*reinterpret_cast<const volatile T*>(addr))
               : "memory");
  return val;
}

template <MmioWidth T>
[[gnu::always_inline]] void write(std::uintptr_t addr, T val) noexcept {
  asm volatile("mov %1, %0" : "=m"(*reinterpret_cast<volatile T*>(addr)) : "r"(val) : "memory");
}

[[gnu::always_inline]] inline void read_barrier() noexcept { asm volatile("lfence" ::: "memory"); }
[[gnu::always_inline]] inline void write_barrier() noexcept { asm volatile("sfence" ::: "memory"); }
[[gnu::always_inline]] inline void full_barrier() noexcept { asm volatile("mfence" ::: "memory"); }
}  // namespace mmio

class PmioResource {
  std::uint16_t m_base{0};
  std::uint8_t m_stride{1};

 public:
  constexpr PmioResource() noexcept = default;
  constexpr explicit PmioResource(std::uint16_t base, std::uint8_t stride = 1) noexcept
      : m_base{base}, m_stride{stride} {}

  constexpr void set_base(std::uint16_t base) noexcept { m_base = base; }
  [[nodiscard]] constexpr std::uint16_t base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::uint8_t stride() const noexcept { return m_stride; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_base != 0; }

  [[nodiscard]] constexpr PmioResource subresource(std::size_t offset) const noexcept {
    return PmioResource{static_cast<std::uint16_t>(m_base + offset * m_stride), m_stride};
  }

  template <PmioWidth T>
  [[gnu::always_inline]] void write(std::size_t offset, T val) const noexcept {
    pmio::write<T>(static_cast<std::uint16_t>(m_base + offset * m_stride), val);
  }

  template <PmioWidth T>
  [[nodiscard, gnu::always_inline]] T read(std::size_t offset) const noexcept {
    return pmio::read<T>(static_cast<std::uint16_t>(m_base + offset * m_stride));
  }
};

class MmioResource {
  memory::VirtualAddress m_base{};
  std::uint8_t m_stride{1};

 public:
  constexpr MmioResource() noexcept = default;
  constexpr explicit MmioResource(memory::VirtualAddress base, std::uint8_t stride = 1) noexcept
      : m_base{base}, m_stride{stride} {}

  constexpr void set_base(memory::VirtualAddress addr) noexcept { m_base = addr; }
  [[nodiscard]] constexpr memory::VirtualAddress base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::uint8_t stride() const noexcept { return m_stride; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return !m_base.is_null(); }

  [[nodiscard]] constexpr MmioResource subresource(std::size_t offset) const noexcept {
    return MmioResource{memory::VirtualAddress{m_base.value() + offset * m_stride}, m_stride};
  }

  template <MmioWidth T>
  [[gnu::always_inline]] void write(std::size_t offset, T val) const noexcept {
    mmio::write<T>(m_base.value() + offset * m_stride, val);
  }

  template <MmioWidth T>
  [[nodiscard, gnu::always_inline]] T read(std::size_t offset) const noexcept {
    return mmio::read<T>(m_base.value() + offset * m_stride);
  }
};

class IoResource {
  std::uintptr_t m_base{0};
  IoType m_type{IoType::PMIO};
  std::uint8_t m_stride{1};

 public:
  constexpr IoResource() noexcept = default;

  constexpr explicit IoResource(IoType type, std::uintptr_t base, std::uint8_t stride = 1) noexcept
      : m_base{base}, m_type{type}, m_stride{stride} {}

  constexpr explicit IoResource(PmioResource pmio_res) noexcept
      : m_base{pmio_res.base()}, m_type{IoType::PMIO}, m_stride{pmio_res.stride()} {}

  constexpr explicit IoResource(MmioResource mmio_res) noexcept
      : m_base{mmio_res.base().value()}, m_type{IoType::MMIO}, m_stride{mmio_res.stride()} {}

  [[nodiscard]] constexpr IoType type() const noexcept { return m_type; }
  [[nodiscard]] constexpr std::uintptr_t base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::uint8_t stride() const noexcept { return m_stride; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_base != 0; }

  [[nodiscard]] constexpr PmioResource as_pmio() const noexcept {
    KASSERT(m_type == IoType::PMIO);
    return PmioResource{static_cast<std::uint16_t>(m_base), m_stride};
  }

  [[nodiscard]] constexpr MmioResource as_mmio() const noexcept {
    KASSERT(m_type == IoType::MMIO);
    return MmioResource{memory::VirtualAddress{m_base}, m_stride};
  }

  template <MmioWidth T>
  [[gnu::always_inline]] void write(std::size_t offset, T val) const noexcept {
    if constexpr (PmioWidth<T>) {
      if (m_type == IoType::PMIO) {
        as_pmio().write<T>(offset, val);
        return;
      }
    } else {
      KASSERT(m_type == IoType::MMIO);
    }

    as_mmio().write<T>(offset, val);
  }

  template <MmioWidth T>
  [[nodiscard, gnu::always_inline]] T read(std::size_t offset) const noexcept {
    if constexpr (PmioWidth<T>) {
      if (m_type == IoType::PMIO) {
        return as_pmio().read<T>(offset);
      }
    } else {
      KASSERT(m_type == IoType::MMIO);
    }

    return as_mmio().read<T>(offset);
  }
};
}  // namespace kernel::hw

export namespace kernel::drivers::uart {
enum class ReceiveError : std::uint8_t {
  Empty,           // Nothing received yet (try_read_char() only)
  Overrun,         // Data lost because the driver didn't read it fast enough
  Parity,          // Hardware detected electrical noise/corruption
  Framing,         // Start/Stop bits misaligned (baud rate mismatch)
  BreakInterrupt,  // Remote device intentionally held the line low
};

class LCR {
  std::uint8_t m_data{0};

 public:
  constexpr explicit LCR(std::uint8_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint8_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, word_length, 0, 2)
  BF_BIT_RW(stop_bits, 2)
  BF_RW(std::uint8_t, parity, 3, 3)
  BF_BIT_RW(break_enable, 6)
  BF_BIT_RW(dlab, 7)  // Divisor Latch Access Bit
};

class FCR {
  std::uint8_t m_data{0};

 public:
  constexpr explicit FCR(std::uint8_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint8_t raw() const noexcept { return m_data; }

  BF_BIT_WO(fifo_enable, 0)
  BF_BIT_WO(clear_rx, 1)
  BF_BIT_WO(clear_tx, 2)
  BF_BIT_WO(dma_mode, 3)
  BF_BIT_WO(enable_64byte_fifo, 5)
  BF_WO(std::uint8_t, trigger_level, 6, 2)
};

class IIR {
  std::uint8_t m_data{0};

 public:
  constexpr explicit IIR(std::uint8_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint8_t raw() const noexcept { return m_data; }

  BF_BIT_RO(interrupt_pending, 0)
  BF_RO(std::uint8_t, interrupt_id, 1, 3)
  BF_BIT_RO(fifo_64byte_enabled, 5)
  BF_RO(std::uint8_t, fifo_status, 6, 2)
};

class LSR {
  std::uint8_t m_data{0};

 public:
  constexpr explicit LSR(std::uint8_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint8_t raw() const noexcept { return m_data; }

  BF_BIT_RO(data_ready, 0)
  BF_BIT_RO(overrun_error, 1)
  BF_BIT_RO(parity_error, 2)
  BF_BIT_RO(framing_error, 3)
  BF_BIT_RO(break_interrupt, 4)
  BF_BIT_RO(thr_empty, 5)
  BF_BIT_RO(transmitter_empty, 6)
  BF_BIT_RO(fifo_error, 7)
};

class IER {
  std::uint8_t m_data{0};

 public:
  constexpr explicit IER(std::uint8_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint8_t raw() const noexcept { return m_data; }

  BF_BIT_RW(rx_available, 0)
  BF_BIT_RW(tx_empty, 1)
  BF_BIT_RW(line_status, 2)
  BF_BIT_RW(modem_status, 3)
};

class MCR {
  std::uint8_t m_data{0};

 public:
  constexpr explicit MCR(std::uint8_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint8_t raw() const noexcept { return m_data; }

  BF_BIT_RW(dtr, 0)
  BF_BIT_RW(rts, 1)
  BF_BIT_RW(out1, 2)
  BF_BIT_RW(out2, 3)
  BF_BIT_RW(loopback, 4)
};

class SerialPort {
  hw::IoResource m_io;
  std::uint8_t m_fifo_depth{1};
  std::uint8_t m_tx_room{0};  // bytes the transmit FIFO is known to take without asking
  bool m_stalled{false};      // last wait timed out; only poll once per byte until it recovers

  REG_WO(THR, 0, std::uint8_t)  // Transmit Holding
  REG_RO(RBR, 0, std::uint8_t)  // Receive Buffer

  // DLAB = 1
  REG_RW(Dll, 0, std::uint8_t)  // Divisor Latch Low
  REG_RW(Dlm, 1, std::uint8_t)  // Divisor Latch High

  REG_RW(Ier, 1, IER)
  REG_RO(Iir, 2, IIR)
  REG_WO(Fcr, 2, FCR)
  REG_RW(Lcr, 3, LCR)
  REG_RW(Mcr, 4, MCR)
  REG_RO(Lsr, 5, LSR)

  template <typename Reg>
    requires klib::bitfield::WritableReg<Reg>
  [[gnu::always_inline]] void write(typename Reg::Type val) const noexcept {
    static_assert(Reg::access != klib::bitfield::Access::RO,
                  "Attempting to write a Read-Only register!");

    if constexpr (std::is_integral_v<typename Reg::Type>) {
      m_io.write<typename Reg::Type>(Reg::offset, val);
    } else {
      using BackingType = decltype(val.raw());
      m_io.write<BackingType>(Reg::offset, val.raw());
    }
  }

  template <typename Reg>
    requires klib::bitfield::ReadableReg<Reg>
  [[nodiscard, gnu::always_inline]] typename Reg::Type read() const noexcept {
    static_assert(Reg::access != klib::bitfield::Access::WO,
                  "Attempting to read a Write-Only register!");

    if constexpr (std::is_integral_v<typename Reg::Type>) {
      return m_io.read<typename Reg::Type>(Reg::offset);
    } else {
      using BackingType = decltype(std::declval<typename Reg::Type>().raw());
      return typename Reg::Type{m_io.read<BackingType>(Reg::offset)};
    }
  }

  [[nodiscard]] bool probe() const noexcept;
  [[nodiscard]] bool wait_for_tx_room() noexcept;
  void put(std::uint8_t byte) noexcept;
  [[nodiscard]] std::expected<char, ReceiveError> take(LSR lsr) const noexcept;

 public:
  static constexpr std::uint32_t DEFAULT_CLOCK_HZ = 1'843'200;

  constexpr explicit SerialPort(hw::IoResource io) noexcept : m_io(io) {}
  [[nodiscard]] std::expected<void, std::string_view> initialize(
      std::uint32_t baud_rate = 115200, std::uint32_t base_clock_hz = DEFAULT_CLOCK_HZ) noexcept;

  [[nodiscard]] bool is_transmit_fifo_empty() const noexcept { return read<Lsr>().get_thr_empty(); }
  [[nodiscard]] bool has_data() const noexcept { return read<Lsr>().get_data_ready(); }

  void append(std::string_view str) noexcept;
  void push(char c) noexcept;
  void append_fill(std::size_t count, char c) noexcept;

  void flush() const noexcept;

  [[nodiscard]] static constexpr char* advance(std::size_t /* n */) noexcept {
    // UARTs are stream devices, not memory buffers. Formatter must fall back
    // to `push()` and `append()`.
    return nullptr;
  }

  [[nodiscard]] std::expected<char, ReceiveError> read_char() const noexcept;
  [[nodiscard]] std::expected<char, ReceiveError> try_read_char() const noexcept;
};
}  // namespace kernel::drivers::uart

export namespace kernel::hw {
inline constexpr std::uint32_t MSR_PLATFORM_INFO = 0xCE;
struct MsrPlatformInfo {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr MsrPlatformInfo() noexcept = default;
  explicit constexpr MsrPlatformInfo(std::uint64_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RO(std::uint8_t, max_non_turbo_ratio, 8, 8)
  BF_BIT_RO(ppin_cap, 23)                // Protected Processor Inventory Number Capability
  BF_BIT_RO(prog_ratio_limit_turbo, 28)  // Programmable Ratio Limit for Turbo Mode
  BF_BIT_RO(prog_tdp_limit_turbo, 29)    // Programmable TDP Limit for Turbo Mode
  BF_BIT_RO(prog_tj_offset, 30)          // Programmable TJ Offset
  BF_RO(std::uint8_t, max_efficiency_ratio, 40, 8)
};

inline constexpr std::uint32_t MSR_AMD_NB_CFG = 0xC001001F;
// AMD Family 10h/15h/16h BKDG: MSRC001_001F [Northbridge Configuration (NB_CFG)]
// Bit 46 (EnableCf8ExtCfg): Enables PCI extended config space [0x100..0xFFF] via 0xCF8
struct AmdNbCfgMsr {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr AmdNbCfgMsr() noexcept = default;
  explicit constexpr AmdNbCfgMsr(std::uint64_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(dis_io_req_lock, 3)
  BF_BIT_RW(dis_dat_msk, 36)
  BF_BIT_RW(enable_cf8_ext_cfg, 46)
  BF_BIT_RW(init_apic_id_cpu_id_lo, 54)
};

inline constexpr std::uint32_t MSR_AMD_CPB_CONTROL = 0x15C;
// AMD Family 10h/15h/16h BKDG: D18F4x15C [Core Performance Boost Control]
// Bits [1:0] = BoostSrc; Fam10h: Bit [2] = NumBoostStates; Fam12h/15h/16h: Bits [4:2]
struct AmdCpbControlReg {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr AmdCpbControlReg() noexcept = default;
  explicit constexpr AmdCpbControlReg(std::uint32_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, boost_src, 0, 2)
  BF_RW(std::uint8_t, num_boost_states, 2, 3)
  BF_BIT_RW(apm_master_en, 7)
  BF_BIT_RW(boost_lock, 31)
};

inline constexpr std::uint32_t MSR_AMD_PSTATE_DEF_BASE = 0xC0010064;
// AMD Family 10h (#31116), Family 15h (#42301), Family 16h (#48751): MSRC001_00[6B:64]
// COF = (100 MHz * (CpuFid + 10h)) / (2^CpuDid)
struct MsrLegacyPStateP0 {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr MsrLegacyPStateP0() noexcept = default;
  explicit constexpr MsrLegacyPStateP0(std::uint64_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, cpu_fid, 0, 6)
  BF_RW(std::uint8_t, cpu_did, 6, 3)
  BF_RW(std::uint8_t, cpu_vid, 9, 7)
  BF_RW(std::uint8_t, idd_value, 32, 8)
  BF_RW(std::uint8_t, idd_div, 40, 2)
  BF_BIT_RW(pstate_en, 63)
};

// AMD Family 17h OSRR (#56255) & Family 19h PPR (#55898) [Zen 1 - Zen 4]: MSRC001_0064
// COF = (CpuFid * 200 MHz) / CpuDfsId
struct MsrZenPStateP0 {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr MsrZenPStateP0() noexcept = default;
  explicit constexpr MsrZenPStateP0(std::uint64_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, cpu_fid, 0, 8)
  BF_RW(std::uint8_t, cpu_dfs_id, 8, 6)
  BF_RW(std::uint8_t, cpu_vid, 14, 8)
  BF_RW(std::uint8_t, idd_value, 22, 8)
  BF_RW(std::uint8_t, idd_div, 30, 2)
  BF_BIT_RW(pstate_en, 63)
};

// AMD Family 1Ah PPR (#57095) [Zen 5]: MSRC001_0064
// COF = CpuFid * 5 MHz
struct MsrZen5PStateP0 {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr MsrZen5PStateP0() noexcept = default;
  explicit constexpr MsrZen5PStateP0(std::uint64_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint16_t, cpu_fid, 0, 12)
  BF_RW(std::uint8_t, cpu_vid, 14, 8)
  BF_RW(std::uint8_t, idd_value, 22, 8)
  BF_RW(std::uint8_t, idd_div, 30, 2)
  BF_BIT_RW(pstate_en, 63)
};

// SYSCALL and SYSRET. The AMD64 manual, volume 2, section 6.1.1, and the SDM, volume 3, section
// 5.8.8, say what each of these does.

inline constexpr std::uint32_t MSR_IA32_STAR = 0xC0000081;
struct MsrSyscallStar {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr MsrSyscallStar() noexcept = default;
  constexpr explicit MsrSyscallStar(std::uint64_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint16_t, syscall_base, 32, 16)
  BF_RW(std::uint16_t, sysret_base, 48, 16)
};

inline constexpr std::uint32_t MSR_IA32_LSTAR = 0xC0000082;
inline constexpr std::uint32_t MSR_IA32_CSTAR = 0xC0000083;
struct MsrSyscallTarget {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr MsrSyscallTarget() noexcept = default;
  constexpr explicit MsrSyscallTarget(memory::VirtualAddress entry) noexcept
      : m_data{entry.value()} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }
  [[nodiscard]] constexpr memory::VirtualAddress entry() const noexcept {
    return memory::VirtualAddress{m_data};
  }
};

inline constexpr std::uint32_t MSR_IA32_FMASK = 0xC0000084;
struct MsrSyscallFlagMask {
 private:
  std::uint64_t m_data{0};

 public:
  constexpr MsrSyscallFlagMask() noexcept = default;
  constexpr explicit MsrSyscallFlagMask(std::uint64_t data) noexcept : m_data{data} {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint32_t, flag_mask, 0, 32)
};

inline constexpr std::uint32_t MSR_IA32_SYSENTER_CS = 0x174;
inline constexpr std::uint32_t MSR_IA32_SYSENTER_ESP = 0x175;
inline constexpr std::uint32_t MSR_IA32_SYSENTER_EIP = 0x176;

inline constexpr std::uint32_t MSR_IA32_FS_BASE = 0xC0000100;
inline constexpr std::uint32_t MSR_IA32_GS_BASE = 0xC0000101;
inline constexpr std::uint32_t MSR_IA32_KERNEL_GS_BASE = 0xC0000102;
}  // namespace kernel::hw

export namespace kernel::hw {
enum class Vendor : std::uint8_t { Unknown, Intel, Amd };

enum class UArch : std::uint16_t {
  Unknown = 0,

  // Intel
  Nehalem,
  Westmere,
  SandyBridge,
  IvyBridge,
  Haswell,
  Broadwell,
  Skylake,
  KabyLake_CoffeeLake,
  IceLake,
  TigerLake,
  AlderLake,
  RaptorLake,
  MeteorLake,
  ArrowLake_LunarLake,

  // Intel HEDT / Server
  CascadeLake,
  SapphireRapids,
  EmeraldRapids,

  // Intel Atom / E-Core Lines
  Silvermont,
  Goldmont,
  Tremont,
  Gracemont,

  // AMD
  K10,
  BulldozerFamily,
  Jaguar_Puma,
  Zen1,
  Zen2,
  Zen3,
  Zen4,
  Zen5
};

enum class Hypervisor : std::uint8_t {
  None,
  Unknown,
  Kvm,
  Vmware,
  HyperV,
  Xen,
  Parallels,
  VirtualBox,
  Qemu,
  Bhyve
};

enum class CoreType : std::uint8_t { Unknown = 0, Atom = 0x20, Core = 0x40 };
enum class CacheType : std::uint8_t { Null = 0, Data = 1, Instruction = 2, Unified = 3 };
enum class PageSize : std::uint8_t { Size4K, Size2M, Size4M, Size1G, Unknown };
enum class TopoLevel : std::uint8_t {
  Invalid = 0,
  SMT = 1,
  Core = 2,
  Module = 3,
  Tile = 4,
  Die = 5,
  Package = 6
};

enum class Reg : std::uint32_t { EAX = 0, EBX = 1, ECX = 2, EDX = 3 };
struct CacheInfo {
  std::uint32_t level;
  CacheType type;
  std::uint32_t size_bytes;
  std::uint32_t ways;
  std::uint32_t line_size;
  std::uint32_t sets;
  std::uint32_t threads_sharing;  // Room for this many SMT threads, not what is really there.
};

struct TlbInfo {
  CacheType type;
  PageSize page_size;
  std::uint32_t entries;
  std::uint32_t ways;  // 0xFF = Fully Associative
};

struct TopologyInfo {
  TopoLevel level_type;
  std::uint32_t logical_processors;
  std::uint32_t id_shift;
};

consteval std::uint32_t make_feat(std::uint32_t leaf, std::uint32_t subleaf, Reg reg,
                                  std::uint32_t bit) {
  std::uint32_t is_ext = (leaf & 0x80000000) ? 1 : 0;
  std::uint32_t base_id = leaf & 0xff;
  return bit | (static_cast<std::uint32_t>(reg) << 5) | (subleaf << 7) | (base_id << 15) |
         (is_ext << 23);
}

constexpr std::uint32_t map_leaf_to_index(std::uint32_t leaf, std::uint32_t subleaf) {
  if (leaf == 1 && subleaf == 0) return 0;
  if (leaf == 7 && subleaf == 0) return 1;
  if (leaf == 7 && subleaf == 1) return 2;
  if (leaf == 0x80000001 && subleaf == 0) return 3;
  if (leaf == 0x80000008 && subleaf == 0) return 4;
  if (leaf == 0xD && subleaf == 1) return 5;
  if (leaf == 5 && subleaf == 0) return 6;
  if (leaf == 0x80000007 && subleaf == 0) return 7;
  return 0xFFFFFFFF;  // Leaf is not pre-cached
}

enum class Feature : std::uint32_t {
  ALWAYS = 0,  // Unconditional Priority-0 baseline target (used by patcher)
  NONE = 1,

  // Base Features: Leaf 1
  SSE3 = make_feat(1, 0, Reg::ECX, 0),
  PCLMULQDQ = make_feat(1, 0, Reg::ECX, 1),
  MONITOR = make_feat(1, 0, Reg::ECX, 3),
  SSSE3 = make_feat(1, 0, Reg::ECX, 9),
  FMA = make_feat(1, 0, Reg::ECX, 12),
  PCID = make_feat(1, 0, Reg::ECX, 17),
  SSE4_1 = make_feat(1, 0, Reg::ECX, 19),
  SSE4_2 = make_feat(1, 0, Reg::ECX, 20),
  X2APIC = make_feat(1, 0, Reg::ECX, 21),
  POPCNT = make_feat(1, 0, Reg::ECX, 23),
  TSC_DEADLINE = make_feat(1, 0, Reg::ECX, 24),
  AES = make_feat(1, 0, Reg::ECX, 25),
  XSAVE = make_feat(1, 0, Reg::ECX, 26),
  OSXSAVE = make_feat(1, 0, Reg::ECX, 27),
  AVX = make_feat(1, 0, Reg::ECX, 28),
  F16C = make_feat(1, 0, Reg::ECX, 29),
  RDRAND = make_feat(1, 0, Reg::ECX, 30),
  HYPERVISOR = make_feat(1, 0, Reg::ECX, 31),

  FPU = make_feat(1, 0, Reg::EDX, 0),
  PSE = make_feat(1, 0, Reg::EDX, 3),
  TSC = make_feat(1, 0, Reg::EDX, 4),
  MSR = make_feat(1, 0, Reg::EDX, 5),
  SCE_RSVD_PLACEHOLDER = 0,  // unused
  MCE = make_feat(1, 0, Reg::EDX, 7),
  APIC = make_feat(1, 0, Reg::EDX, 9),
  SEP = make_feat(1, 0, Reg::EDX, 11),
  PGE = make_feat(1, 0, Reg::EDX, 13),
  MCA = make_feat(1, 0, Reg::EDX, 14),
  CMOV = make_feat(1, 0, Reg::EDX, 15),
  PAT = make_feat(1, 0, Reg::EDX, 16),
  CLFLUSH = make_feat(1, 0, Reg::EDX, 19),
  ACPI = make_feat(1, 0, Reg::EDX, 22),
  SSE = make_feat(1, 0, Reg::EDX, 25),
  SSE2 = make_feat(1, 0, Reg::EDX, 26),
  HTT = make_feat(1, 0, Reg::EDX, 28),

  // MONITOR/MWAIT Features: Leaf 5, Subleaf 0
  MWAIT_EXT = make_feat(5, 0, Reg::ECX, 0),
  IBE = make_feat(5, 0, Reg::ECX, 1),

  // Extended Features: Leaf 7, Subleaf 0
  FSGSBASE = make_feat(7, 0, Reg::EBX, 0),
  SGX = make_feat(7, 0, Reg::EBX, 2),
  BMI1 = make_feat(7, 0, Reg::EBX, 3),
  AVX2 = make_feat(7, 0, Reg::EBX, 5),
  SMEP = make_feat(7, 0, Reg::EBX, 7),
  BMI2 = make_feat(7, 0, Reg::EBX, 8),
  ERMS = make_feat(7, 0, Reg::EBX, 9),
  INVPCID = make_feat(7, 0, Reg::EBX, 10),
  AVX512F = make_feat(7, 0, Reg::EBX, 16),
  RDSEED = make_feat(7, 0, Reg::EBX, 18),
  SMAP = make_feat(7, 0, Reg::EBX, 20),
  CLFLUSHOPT = make_feat(7, 0, Reg::EBX, 23),
  CLWB = make_feat(7, 0, Reg::EBX, 24),
  SHA = make_feat(7, 0, Reg::EBX, 29),
  AVX512BW = make_feat(7, 0, Reg::EBX, 30),

  UMIP = make_feat(7, 0, Reg::ECX, 2),
  PKU = make_feat(7, 0, Reg::ECX, 3),
  WAITPKG = make_feat(7, 0, Reg::ECX, 5),
  CET_SHSTK = make_feat(7, 0, Reg::ECX, 7),
  GFNI = make_feat(7, 0, Reg::ECX, 8),
  VAES = make_feat(7, 0, Reg::ECX, 9),
  AVX512_VNNI = make_feat(7, 0, Reg::ECX, 11),
  LA57 = make_feat(7, 0, Reg::ECX, 16),

  SERIALIZE = make_feat(7, 0, Reg::EDX, 14),
  HYBRID = make_feat(7, 0, Reg::EDX, 15),
  CET_IBT = make_feat(7, 0, Reg::EDX, 20),
  AMX_BF16 = make_feat(7, 0, Reg::EDX, 22),
  AMX_TILE = make_feat(7, 0, Reg::EDX, 24),
  CORE_CAPABILITIES = make_feat(7, 0, Reg::EDX, 30),

  // Extended Features: Leaf 7, Subleaf 1
  FRED = make_feat(7, 1, Reg::EAX, 17),
  AVX10 = make_feat(7, 1, Reg::EDX, 19),
  APX_F = make_feat(7, 1, Reg::EDX, 21),
  LAM = make_feat(7, 1, Reg::EAX, 26),

  // XSAVE features: Leaf 0xD, Subleaf 1
  XSAVEOPT = make_feat(0xD, 1, Reg::EAX, 0),
  XSAVEC = make_feat(0xD, 1, Reg::EAX, 1),
  XSS = make_feat(0xD, 1, Reg::EAX, 3),
  XFD = make_feat(0xD, 1, Reg::EAX, 4),

  // AMD/Intel Extended Features: Leaf 0x80000001
  SVM = make_feat(0x80000001, 0, Reg::ECX, 2),
  EXT_APIC = make_feat(0x80000001, 0, Reg::ECX, 3),
  LZCNT = make_feat(0x80000001, 0, Reg::ECX, 5),
  MONITORX = make_feat(0x80000001, 0, Reg::ECX, 29),
  TCE = make_feat(0x80000001, 0, Reg::ECX, 17),

  SYSCALL = make_feat(0x80000001, 0, Reg::EDX, 11),
  NX = make_feat(0x80000001, 0, Reg::EDX, 20),
  GIB = make_feat(0x80000001, 0, Reg::EDX, 26),
  RDTSCP = make_feat(0x80000001, 0, Reg::EDX, 27),
  LM = make_feat(0x80000001, 0, Reg::EDX, 29),

  // Leaf 0x80000007
  AMD_HWPSTATE = make_feat(0x80000007, 0, Reg::EDX, 7),
  INVARIANT_TSC = make_feat(0x80000007, 0, Reg::EDX, 8),
  AMD_CPB = make_feat(0x80000007, 0, Reg::EDX, 9),

  // Leaf 0x80000008
  INVLPGB = make_feat(0x80000008, 0, Reg::EBX, 3),
};

class alignas(std::hardware_destructive_interference_size) CpuInfo {
  friend class CpuProfileManager;

  alignas(64) std::array<std::array<std::uint32_t, 4>, 8> m_leaves{};

  Vendor m_vendor = Vendor::Unknown;
  Hypervisor m_hypervisor = Hypervisor::None;
  UArch m_uarch = UArch::Unknown;

  std::uint32_t m_clflush_size{0};

  std::uint32_t m_max_leaf{0};
  std::uint32_t m_max_ext_leaf{0};
  std::uint8_t m_apic_id_core_id_size{0};

  bool m_is_virtualized{false};
  std::uint8_t m_stepping{0};

  std::uint32_t m_phys_addr_bits{0};
  std::uint32_t m_virt_addr_bits{0};

  std::uint32_t m_family{0};
  std::uint32_t m_model{0};
  std::uint32_t m_processor_type{0};

  CoreType m_core_type{CoreType::Unknown};

  std::uint32_t m_base_mhz{0};
  std::uint32_t m_max_mhz{0};
  std::uint32_t m_bus_mhz{0};

  std::array<char, 13> m_vendor_string{};
  std::array<char, 49> m_brand_string{};

  std::size_t m_num_caches{0};
  std::size_t m_caches_cap{16};
  CacheInfo* m_caches_ptr{nullptr};
  bool m_caches_truncated{false};
  std::array<CacheInfo, 16> m_inline_caches{};

  std::size_t m_num_tlbs{0};
  std::size_t m_tlbs_cap{16};
  TlbInfo* m_tlbs_ptr{nullptr};
  bool m_tlbs_truncated{false};
  std::array<TlbInfo, 16> m_inline_tlbs{};

  std::size_t m_num_topology{0};
  std::size_t m_topology_cap{8};
  TopologyInfo* m_topology_ptr{nullptr};
  bool m_topology_truncated{false};
  std::array<TopologyInfo, 8> m_inline_topology{};

  void parse_fms(std::uint32_t eax) noexcept;
  void parse_frequencies() noexcept;
  void parse_brand() noexcept;
  void parse_caches(bool can_alloc) noexcept;
  void parse_tlb(bool can_alloc) noexcept;
  void parse_topology(bool can_alloc) noexcept;
  void parse_hypervisor() noexcept;

  [[nodiscard]] UArch decode_uarch() const noexcept;

 public:
  struct Registers {
    std::uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
  };

  static Registers query(std::uint32_t leaf, std::uint32_t subleaf = 0) noexcept {
    Registers r;
    __cpuid_count(leaf, subleaf, r.eax, r.ebx, r.ecx, r.edx);
    return r;
  }

  [[nodiscard]] Vendor vendor() const noexcept { return m_vendor; }
  [[nodiscard]] Hypervisor hypervisor() const noexcept { return m_hypervisor; }
  [[nodiscard]] UArch microarchitecture() const noexcept { return m_uarch; }
  [[nodiscard]] std::string_view vendor_string() const noexcept { return {m_vendor_string.data()}; }
  [[nodiscard]] std::string_view brand_string() const noexcept { return {m_brand_string.data()}; }
  [[nodiscard]] bool is_virtualized() const noexcept { return m_is_virtualized; }

  [[nodiscard]] std::uint32_t clflush_size() const noexcept { return m_clflush_size; }
  [[nodiscard]] std::uint32_t phys_addr_bits() const noexcept { return m_phys_addr_bits; }
  [[nodiscard]] std::uint32_t virt_addr_bits() const noexcept { return m_virt_addr_bits; }

  [[nodiscard]] std::uint32_t family() const noexcept { return m_family; }
  [[nodiscard]] std::uint32_t model() const noexcept { return m_model; }
  [[nodiscard]] std::uint32_t stepping() const noexcept { return m_stepping; }
  [[nodiscard]] std::uint32_t processor_type() const noexcept { return m_processor_type; }
  [[nodiscard]] CoreType core_type() const noexcept { return m_core_type; }

  [[nodiscard]] std::uint32_t base_mhz() const noexcept { return m_base_mhz; }
  [[nodiscard]] std::uint32_t max_mhz() const noexcept { return m_max_mhz; }
  [[nodiscard]] std::uint32_t bus_mhz() const noexcept { return m_bus_mhz; }

  [[nodiscard]] std::span<const CacheInfo> caches() const noexcept {
    return {m_caches_ptr != nullptr ? m_caches_ptr : m_inline_caches.data(), m_num_caches};
  }

  [[nodiscard]] std::span<const TlbInfo> tlbs() const noexcept {
    return {m_tlbs_ptr != nullptr ? m_tlbs_ptr : m_inline_tlbs.data(), m_num_tlbs};
  }

  [[nodiscard]] std::span<const TopologyInfo> topology() const noexcept {
    return {m_topology_ptr != nullptr ? m_topology_ptr : m_inline_topology.data(), m_num_topology};
  }

  [[nodiscard]] std::uint32_t max_leaf() const noexcept { return m_max_leaf; }
  [[nodiscard]] std::uint32_t max_ext_leaf() const noexcept { return m_max_ext_leaf; }
  [[nodiscard]] std::uint8_t apic_id_core_id_size() const noexcept {
    return m_apic_id_core_id_size;
  }

  template <Feature F>
  [[nodiscard]] constexpr bool has() const noexcept {
    if constexpr (F == Feature::ALWAYS) {
      return true;
    } else if constexpr (F == Feature::NONE) {
      return false;
    } else {
      constexpr auto val = static_cast<std::uint32_t>(F);
      constexpr std::uint32_t leaf_base = (val >> 15) & 0xFF;
      constexpr std::uint32_t is_ext = (val >> 23) & 0x1;
      constexpr std::uint32_t leaf = is_ext ? leaf_base | 0x80000000 : leaf_base;
      constexpr std::uint32_t subleaf = (val >> 7) & 0xFF;

      constexpr std::uint32_t bit = val & 0x1F;
      constexpr std::uint32_t reg = (val >> 5) & 0x3;
      constexpr std::uint32_t cache_idx = map_leaf_to_index(leaf, subleaf);

      if constexpr (cache_idx != 0xFFFFFFFF) {
        return (m_leaves[cache_idx][reg] & (1u << bit)) != 0;
      } else {
        if (is_ext) {
          if (leaf > m_max_ext_leaf) {
            return false;
          }
        } else {
          if (leaf > m_max_leaf) {
            return false;
          }
        }

        auto [eax, ebx, ecx, edx] = query(leaf, subleaf);
        if constexpr (reg == static_cast<std::uint32_t>(Reg::EAX)) {
          return (eax & (1u << bit)) != 0;
        } else if constexpr (reg == static_cast<std::uint32_t>(Reg::EBX)) {
          return (ebx & (1u << bit)) != 0;
        } else if constexpr (reg == static_cast<std::uint32_t>(Reg::ECX)) {
          return (ecx & (1u << bit)) != 0;
        } else {
          return (edx & (1u << bit)) != 0;
        }
      }
    }
  }

  [[nodiscard]] constexpr bool has(Feature feat) const noexcept {
    if (feat == Feature::ALWAYS) {
      return true;
    }

    if (feat == Feature::NONE) {
      return false;
    }

    auto val = static_cast<std::uint32_t>(feat);
    std::uint32_t leaf_base = (val >> 15) & 0xFF;
    std::uint32_t is_ext = (val >> 23) & 0x1;
    std::uint32_t leaf = is_ext ? (leaf_base | 0x80000000) : leaf_base;
    std::uint32_t subleaf = (val >> 7) & 0xFF;

    std::uint32_t bit = val & 0x1F;
    std::uint32_t reg = (val >> 5) & 0x3;
    std::uint32_t cache_idx = map_leaf_to_index(leaf, subleaf);

    if (cache_idx != 0xFFFFFFFF) [[likely]] {
      return (m_leaves[cache_idx][reg] & (1u << bit)) != 0;
    }

    if (is_ext) {
      if (leaf > m_max_ext_leaf) {
        return false;
      }
    } else {
      if (leaf > m_max_leaf) {
        return false;
      }
    }

    auto [eax, ebx, ecx, edx] = query(leaf, subleaf);

    if (reg == static_cast<std::uint32_t>(Reg::EAX)) {
      return (eax & (1u << bit)) != 0;
    }

    if (reg == static_cast<std::uint32_t>(Reg::EBX)) {
      return (ebx & (1u << bit)) != 0;
    }

    if (reg == static_cast<std::uint32_t>(Reg::ECX)) {
      return (ecx & (1u << bit)) != 0;
    }

    return (edx & (1u << bit)) != 0;
  }

  void initialize(bool can_alloc = false) noexcept;
  void reparse_if_truncated() noexcept;
};

class CpuProfileManager {
  struct ProfileNode {
    std::atomic<std::uint64_t> fingerprint{0};
    CpuInfo info{};
    std::atomic<ProfileNode*> next{nullptr};
  };

  // Static storage for the early pre-heap BSP profile; additional distinct profiles chain onto
  // the heap-allocated singly-linked list once memory::initialize() has completed.
  ProfileNode m_bsp_profile{};
  std::atomic<bool> m_bsp_initialized{false};
  ProfileNode* m_tail{&m_bsp_profile};

  static std::uint64_t generate_fingerprint() noexcept;
  [[nodiscard]] const CpuInfo* find(std::uint64_t fingerprint) const noexcept;

 public:
  const CpuInfo* register_cpu() noexcept;
  void refresh_bsp_after_heap() noexcept;
  [[nodiscard]] const CpuInfo* get_current() const noexcept;
};

inline CpuProfileManager profile_manager;
}  // namespace kernel::hw

export namespace kernel::hw::gdt {
//   syscall: CS = STAR[47:32],     SS = STAR[47:32] + 8
//   sysret:  SS = STAR[63:48] + 8, CS = STAR[63:48] + 16
enum class Selector : std::uint16_t {
  Null = 0x00,
  KernelCode = 0x08,
  KernelData = 0x10,
  UserData = 0x18,  // sysret SS (0x10 + 8) | RPL 3 = 0x1B
  UserCode = 0x20,  // sysret CS (0x10 + 16) | RPL 3 = 0x23
  Tss = 0x28        // 16-byte System Segment (spans 0x28 and 0x30)
};

enum class PrivilegeLevel : std::uint8_t { Ring0 = 0, Ring3 = 3 };
[[nodiscard]] constexpr Selector with_rpl(Selector sel, PrivilegeLevel rpl) noexcept {
  return static_cast<Selector>(std::to_underlying(sel) | std::to_underlying(rpl));
}

enum class SegmentFlags : std::uint64_t {
  Accessed = 1ul << 40,
  ReadWrite = 1ul << 41,  // Readable for Code, Writable for Data
  Conforming = 1ul << 42,
  Executable = 1ul << 43,  // Code Segment
  UserType = 1ul << 44,    // 1 = Code/Data, 0 = System (TSS/LDT)
  DplRing0 = 0ul << 45,
  DplRing3 = 3ul << 45,
  Present = 1ul << 47,
  LongMode = 1ul << 53,    // 64-bit code segment flag (L)
  Granularity = 1ul << 55  // 4KB page granularity
};
}  // namespace kernel::hw::gdt

export template <>
struct erebus::enable_bitmask_ops<kernel::hw::gdt::SegmentFlags> : std::true_type {};

export namespace kernel::hw::gdt {

enum class IstIndex : std::uint8_t {
  None = 0,
  Ist1 = 1,
  Ist2 = 2,
  Ist3 = 3,
  Ist4 = 4,
  Ist5 = 5,
  Ist6 = 6,
  Ist7 = 7
};

inline constexpr IstIndex DOUBLE_FAULT_IST = IstIndex::Ist1;
inline constexpr IstIndex NMI_IST = IstIndex::Ist2;
inline constexpr IstIndex MACHINE_CHECK_IST = IstIndex::Ist3;
inline constexpr IstIndex DEBUG_IST = IstIndex::Ist4;

// Kept free at the top of each IST stack. The first word holds the CPU's own PerCpu: NMI, #MC and
// #DF can arrive between SWAPGS and the return to ring 3, so their entry finds the right GS base
// there. Sixteen keep the frame aligned.
inline constexpr std::size_t IST_STACK_RESERVE = 16;

struct [[gnu::packed]] TaskStateSegment {
  std::uint32_t reserved0{0};
  std::uint64_t rsp0{0};  // Ring 0 Stack Pointer
  std::uint64_t rsp1{0};
  std::uint64_t rsp2{0};
  std::uint64_t reserved1{0};
  std::uint64_t ist[7]{};  // Interrupt Stack Tables
  std::uint64_t reserved2{0};
  std::uint16_t reserved3{0};
  std::uint16_t iopb_offset{sizeof(TaskStateSegment)};  // Disable I/O bitmap
};

struct [[gnu::packed]] GdtDescriptor {
  std::uint16_t size;
  std::uint64_t offset;
};

class GdtEntry {
  friend class GlobalDescriptorTable;
  explicit constexpr GdtEntry(std::uint64_t value) : m_value(value) {}
  std::uint64_t m_value{0};

 public:
  consteval GdtEntry() = default;

  [[nodiscard]] static consteval GdtEntry create_segment(bool is_code, PrivilegeLevel dpl) {
    auto flags = SegmentFlags::UserType | SegmentFlags::Present | SegmentFlags::ReadWrite;

    if (is_code) {
      flags = flags | SegmentFlags::Executable | SegmentFlags::LongMode;
    }

    if (dpl == PrivilegeLevel::Ring3) {
      flags = flags | SegmentFlags::DplRing3;
    }

    return GdtEntry(std::to_underlying(flags));
  }

  [[nodiscard]] constexpr std::uint64_t raw() const { return m_value; }
};

class alignas(std::hardware_destructive_interference_size) GlobalDescriptorTable {
 public:
  static constexpr std::size_t TotalEntries = 7;  // Null, KC, KD, UD, UC, TSS(2)
 private:
  alignas(16) std::array<GdtEntry, TotalEntries> m_entries{};
  TaskStateSegment m_tss{};

  [[nodiscard]] static std::array<GdtEntry, 2> make_tss_descriptors(
      const TaskStateSegment& tss) noexcept;

 public:
  constexpr GlobalDescriptorTable() noexcept {
    m_entries[0] = GdtEntry();                                              // Null
    m_entries[1] = GdtEntry::create_segment(true, PrivilegeLevel::Ring0);   // 0x08: Kernel Code
    m_entries[2] = GdtEntry::create_segment(false, PrivilegeLevel::Ring0);  // 0x10: Kernel Data
    m_entries[3] = GdtEntry::create_segment(false, PrivilegeLevel::Ring3);  // 0x18: User Data
    m_entries[4] = GdtEntry::create_segment(true, PrivilegeLevel::Ring3);   // 0x20: User Code
  }

  void load() noexcept;

  GlobalDescriptorTable& set_kernel_stack(memory::VirtualAddress stack_top) noexcept {
    m_tss.rsp0 = stack_top.value();
    return *this;
  }

  GlobalDescriptorTable& set_interrupt_stack(IstIndex idx,
                                             memory::VirtualAddress stack_top) noexcept {
    if (idx != IstIndex::None) {
      m_tss.ist[std::to_underlying(idx) - 1] = stack_top.value();
    }

    return *this;
  }

  [[nodiscard]] memory::VirtualAddress interrupt_stack(IstIndex idx) const noexcept {
    return idx == IstIndex::None ? memory::VirtualAddress{}
                                 : memory::VirtualAddress{m_tss.ist[std::to_underlying(idx) - 1]};
  }

  [[nodiscard]] memory::VirtualAddress kernel_stack() const noexcept {
    return memory::VirtualAddress{m_tss.rsp0};
  }
};
}  // namespace kernel::hw::gdt

export namespace kernel::hw::gs {
template <std::size_t Offset, typename T>
[[nodiscard, gnu::always_inline]] T read() noexcept {
  if constexpr (sizeof(T) == 8) {
    std::uint64_t val;
    asm volatile("movq %%gs:%c1, %0" : "=r"(val) : "i"(Offset) : "memory");
    return std::bit_cast<T>(val);
  } else if constexpr (sizeof(T) == 4) {
    std::uint32_t val;
    asm volatile("movl %%gs:%c1, %0" : "=r"(val) : "i"(Offset) : "memory");
    return std::bit_cast<T>(val);
  } else if constexpr (sizeof(T) == 2) {
    std::uint16_t val;
    asm volatile("movw %%gs:%c1, %0" : "=r"(val) : "i"(Offset) : "memory");
    return std::bit_cast<T>(val);
  } else if constexpr (sizeof(T) == 1) {
    std::uint8_t val;
    asm volatile("movb %%gs:%c1, %0" : "=r"(val) : "i"(Offset) : "memory");
    return std::bit_cast<T>(val);
  }
}

template <std::size_t Offset, typename T>
[[gnu::always_inline]] void write(T value) noexcept {
  if constexpr (sizeof(T) == 8) {
    asm volatile("movq %0, %%gs:%c1"
                 :
                 : "re"(std::bit_cast<std::uint64_t>(value)), "i"(Offset)
                 : "memory");
  } else if constexpr (sizeof(T) == 4) {
    asm volatile("movl %0, %%gs:%c1"
                 :
                 : "re"(std::bit_cast<std::uint32_t>(value)), "i"(Offset)
                 : "memory");
  } else if constexpr (sizeof(T) == 2) {
    asm volatile("movw %0, %%gs:%c1"
                 :
                 : "re"(std::bit_cast<std::uint16_t>(value)), "i"(Offset)
                 : "memory");
  } else if constexpr (sizeof(T) == 1) {
    asm volatile("movb %0, %%gs:%c1"
                 :
                 : "re"(std::bit_cast<std::uint8_t>(value)), "i"(Offset)
                 : "memory");
  }
}

template <std::size_t Offset, std::size_t Size>
[[gnu::always_inline]] void inc() noexcept {
  if constexpr (Size == 8) {
    asm volatile("incq %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  } else if constexpr (Size == 4) {
    asm volatile("incl %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  } else if constexpr (Size == 2) {
    asm volatile("incw %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  } else if constexpr (Size == 1) {
    asm volatile("incb %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  }
}

template <std::size_t Offset, std::size_t Size>
[[gnu::always_inline]] void dec() noexcept {
  if constexpr (Size == 8) {
    asm volatile("decq %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  } else if constexpr (Size == 4) {
    asm volatile("decl %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  } else if constexpr (Size == 2) {
    asm volatile("decw %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  } else if constexpr (Size == 1) {
    asm volatile("decb %%gs:%c0" : : "i"(Offset) : "memory", "cc");
  }
}

template <std::size_t Offset>
[[gnu::always_inline]] void set_bits(std::uint8_t mask) noexcept {
  asm volatile("orb %1, %%gs:%c0" : : "i"(Offset), "iq"(mask) : "memory", "cc");
}

template <std::size_t Offset>
[[nodiscard, gnu::always_inline]] std::uint8_t fetch_clear_bits(std::uint8_t mask) noexcept {
  std::uint8_t old;
  std::uint8_t next;
  asm volatile(
      "movb %%gs:%c[where], %[old]\n"
      "1:\n"
      "movb %[old], %[next]\n"
      "andb %[keep], %[next]\n"
      "cmpxchgb %[next], %%gs:%c[where]\n"
      "jne 1b\n"
      : [old] "=&a"(old), [next] "=&q"(next)
      : [where] "i"(Offset), [keep] "iq"(static_cast<std::uint8_t>(~mask))
      : "memory", "cc");
  return old;
}

template <std::size_t Offset, std::size_t Size, std::uint32_t Amount>
[[gnu::always_inline]] void add() noexcept {
  if constexpr (Size == 8) {
    static_assert(Amount <= 0x7FFF'FFFF, "addq imm32 is sign-extended on x86-64");
    asm volatile("addq %1, %%gs:%c0" : : "i"(Offset), "e"(Amount) : "memory", "cc");
  } else if constexpr (Size == 4) {
    asm volatile("addl %1, %%gs:%c0" : : "i"(Offset), "i"(Amount) : "memory", "cc");
  } else if constexpr (Size == 2) {
    asm volatile("addw %1, %%gs:%c0" : : "i"(Offset), "i"(Amount) : "memory", "cc");
  } else if constexpr (Size == 1) {
    asm volatile("addb %1, %%gs:%c0" : : "i"(Offset), "i"(Amount) : "memory", "cc");
  }
}

template <std::size_t Offset, std::size_t Size, std::uint32_t Amount>
[[gnu::always_inline]] void sub() noexcept {
  if constexpr (Size == 8) {
    static_assert(Amount <= 0x7FFF'FFFF, "subq imm32 is sign-extended on x86-64");
    asm volatile("subq %1, %%gs:%c0" : : "i"(Offset), "e"(Amount) : "memory", "cc");
  } else if constexpr (Size == 4) {
    asm volatile("subl %1, %%gs:%c0" : : "i"(Offset), "i"(Amount) : "memory", "cc");
  } else if constexpr (Size == 2) {
    asm volatile("subw %1, %%gs:%c0" : : "i"(Offset), "i"(Amount) : "memory", "cc");
  } else if constexpr (Size == 1) {
    asm volatile("subb %1, %%gs:%c0" : : "i"(Offset), "i"(Amount) : "memory", "cc");
  }
}
}  // namespace kernel::hw::gs

export namespace kernel::hw::ipi {
using Function = void (*)(void* arg);
using Selector = bool (*)(std::uint32_t cpu, const void* ctx);
enum class Wait : bool {
  No = false,
  Yes = true,
};

std::expected<void, Error> call(std::uint32_t cpu, Function fn, void* arg,
                                Wait wait = Wait::Yes) noexcept;
std::uint32_t call_many(Selector select, const void* ctx, Function fn, void* arg,
                        Wait wait = Wait::Yes) noexcept;
void call_all(Function fn, void* arg, Wait wait = Wait::Yes) noexcept;
void send_reschedule(std::uint32_t cpu) noexcept;
void poll() noexcept;
void initialize() noexcept;

inline std::uint32_t call_others(Function fn, void* arg, Wait wait = Wait::Yes) noexcept {
  return call_many(nullptr, nullptr, fn, arg, wait);
}
}  // namespace kernel::hw::ipi

export namespace kernel::hw::syscall {
void initialize() noexcept;
[[nodiscard]] bool is_entry_ip(std::uint64_t rip) noexcept;
}  // namespace kernel::hw::syscall
