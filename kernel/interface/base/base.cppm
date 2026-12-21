module;

#include <boot/limine.h>

#include <macros/bitfield.hpp>

export module erebus.kernel:base;

export import erebus.api;
export import erebus.base;
export import erebus.format;
import std;

export namespace kernel::boot {
inline constexpr std::uint64_t BASE_REVISION = 6;

extern volatile limine_rsdp_request rsdp_request;
extern volatile limine_hhdm_request hhdm_request;
extern volatile limine_memmap_request memmap_request;
extern volatile limine_mp_request mp_request;
extern volatile limine_executable_address_request executable_address_request;
extern volatile limine_executable_file_request executable_file_request;
extern volatile limine_module_request module_request;
extern volatile limine_framebuffer_request framebuffer_request;

void validate() noexcept;
}  // namespace kernel::boot

export namespace kernel {
using ::erebus::abi::Error;
using ::erebus::abi::to_string;

[[nodiscard]] constexpr bool IsSuccess(Error e) noexcept { return ::erebus::abi::is_success(e); }
[[nodiscard]] constexpr bool IsError(Error e) noexcept { return ::erebus::abi::is_error(e); }
[[nodiscard]] constexpr std::uint32_t GetErrorSubsystem(Error e) noexcept {
  return ::erebus::abi::error_subsystem(e);
}
}  // namespace kernel

export namespace kernel::core::syscall {
using ::erebus::abi::BootInfo;
using ::erebus::abi::decode_error;
using ::erebus::abi::encode_error;
using ::erebus::abi::Family;
using ::erebus::abi::FAMILY_BITS;
using ::erebus::abi::FAMILY_COUNT;
using ::erebus::abi::family_of;
using ::erebus::abi::FUNCTION_BITS;
using ::erebus::abi::FUNCTION_MASK;
using ::erebus::abi::function_of;
using ::erebus::abi::make_number;
using ::erebus::abi::MAX_LOG_BYTES;
using ::erebus::abi::MemoryInfo;
using ::erebus::abi::Syscall;
}  // namespace kernel::core::syscall

export namespace kernel::memory {
class PhysicalAddress {
 public:
  using ValueType = std::uintptr_t;
  using OffsetType = std::ptrdiff_t;

 private:
  ValueType m_address{0};

 public:
  constexpr PhysicalAddress() noexcept = default;
  constexpr explicit PhysicalAddress(ValueType address) noexcept : m_address{address} {}

  explicit PhysicalAddress(std::nullptr_t) =
      delete ("PhysicalAddress cannot be constructed from nullptr; use PhysicalAddress{}");

  template <typename T>
  explicit PhysicalAddress(T*) =
      delete ("PhysicalAddress cannot be constructed from a virtual pointer");

  [[nodiscard]] static constexpr PhysicalAddress from_pfn(std::uint64_t pfn,
                                                          unsigned page_shift = 12) noexcept {
    [[assume(page_shift < 64u)]];
    return PhysicalAddress{(pfn << page_shift)};
  }

  [[nodiscard]] constexpr ValueType value() const noexcept { return m_address; }
  [[nodiscard]] constexpr bool is_null() const noexcept { return m_address == 0; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_address != 0; }
  [[nodiscard]] constexpr explicit operator std::uint64_t() const noexcept { return m_address; }
  [[nodiscard]] constexpr std::uint64_t pfn(unsigned page_shift = 12) const noexcept {
    [[assume(page_shift < 64u)]];
    return (m_address >> page_shift);
  }

  [[nodiscard]] constexpr ValueType page_offset(std::size_t page_size = 0x1000) const noexcept {
    return m_address & (page_size - 1);
  }

  [[nodiscard]] constexpr bool in_range(PhysicalAddress base, std::size_t size) const noexcept {
    return m_address >= base.m_address && (m_address - base.m_address) < size;
  }

  [[nodiscard]] constexpr std::optional<PhysicalAddress> checked_add(
      std::size_t bytes) const noexcept {
    if (bytes > std::numeric_limits<ValueType>::max() - m_address) [[unlikely]] {
      return std::nullopt;
    }

    return PhysicalAddress{m_address + bytes};
  }

  [[nodiscard]] friend constexpr auto operator<=>(PhysicalAddress,
                                                  PhysicalAddress) noexcept = default;

  [[nodiscard]] friend constexpr PhysicalAddress operator+(PhysicalAddress addr,
                                                           OffsetType offset) noexcept {
    return PhysicalAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator+(OffsetType offset,
                                                           PhysicalAddress addr) noexcept {
    return PhysicalAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator-(PhysicalAddress addr,
                                                           OffsetType offset) noexcept {
    return PhysicalAddress{addr.m_address - static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr OffsetType operator-(PhysicalAddress lhs,
                                                      PhysicalAddress rhs) noexcept {
    return static_cast<OffsetType>(lhs.m_address - rhs.m_address);
  }

  constexpr PhysicalAddress& operator+=(OffsetType offset) noexcept {
    m_address += static_cast<ValueType>(offset);
    return *this;
  }

  constexpr PhysicalAddress& operator-=(OffsetType offset) noexcept {
    m_address -= static_cast<ValueType>(offset);
    return *this;
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator&(PhysicalAddress addr,
                                                           ValueType mask) noexcept {
    return PhysicalAddress{addr.m_address & mask};
  }

  [[nodiscard]] friend constexpr PhysicalAddress operator|(PhysicalAddress addr,
                                                           ValueType mask) noexcept {
    return PhysicalAddress{addr.m_address | mask};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr PhysicalAddress align_up(ValueType alignment) const noexcept {
    return PhysicalAddress{klib::maths::align_up(m_address, alignment)};
  }

  [[nodiscard]] constexpr auto align_up_checked(ValueType alignment) const noexcept
      -> std::optional<PhysicalAddress> {
    if (auto aligned = klib::maths::align_up_checked(m_address, alignment)) {
      return PhysicalAddress{*aligned};
    }

    return std::nullopt;
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr PhysicalAddress align_down(ValueType alignment) const noexcept {
    return PhysicalAddress{klib::maths::align_down(m_address, alignment)};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr bool is_aligned(ValueType alignment) const noexcept {
    return klib::maths::is_aligned(m_address, alignment);
  }
};

class VirtualAddress {
 public:
  using ValueType = std::uintptr_t;
  using OffsetType = std::ptrdiff_t;

 private:
  ValueType m_address{0};

 public:
  constexpr VirtualAddress() noexcept = default;
  constexpr explicit VirtualAddress(ValueType address) noexcept : m_address{address} {}

  template <typename T>
  explicit VirtualAddress(T* ptr) noexcept : m_address{reinterpret_cast<ValueType>(ptr)} {}
  constexpr explicit VirtualAddress(std::nullptr_t) noexcept : m_address{0} {}

  template <typename T>
  [[nodiscard]] T* as() const noexcept {
    return reinterpret_cast<T*>(m_address);
  }
  [[nodiscard]] constexpr ValueType value() const noexcept { return m_address; }

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_address != 0; }
  [[nodiscard]] constexpr bool is_null() const noexcept { return m_address == 0; }

  [[nodiscard]] constexpr bool is_upper_half() const noexcept { return (m_address >> 63) != 0; }
  [[nodiscard]] constexpr bool is_lower_half() const noexcept { return (m_address >> 63) == 0; }

  [[nodiscard]] constexpr VirtualAddress canonicalize(unsigned va_bits = 48) const noexcept {
    [[assume(va_bits >= 32u && va_bits <= 64u)]];
    if (va_bits == 64) {
      return *this;
    }

    unsigned shift = 64u - va_bits;
    auto signed_addr = static_cast<std::int64_t>(m_address << shift) >> shift;
    return VirtualAddress{static_cast<ValueType>(signed_addr)};
  }

  [[nodiscard]] constexpr bool is_canonical(unsigned va_bits = 48) const noexcept {
    return canonicalize(va_bits).m_address == m_address;
  }

  [[nodiscard]] constexpr ValueType page_offset(std::size_t align = 0x1000) const noexcept {
    return m_address & (align - 1);
  }

  // Generic page-table index for level in [1, 5] (PML1..PML5).
  [[nodiscard]] constexpr ValueType pt_index(unsigned level) const noexcept {
    [[assume(level >= 1 && level <= 5)]];
    return (m_address >> (12u + (level - 1u) * 9u)) & 0x1FFu;
  }

  [[nodiscard]] constexpr ValueType pml1_index() const noexcept { return pt_index(1); }
  [[nodiscard]] constexpr ValueType pml2_index() const noexcept { return pt_index(2); }
  [[nodiscard]] constexpr ValueType pml3_index() const noexcept { return pt_index(3); }
  [[nodiscard]] constexpr ValueType pml4_index() const noexcept { return pt_index(4); }
  [[nodiscard]] constexpr ValueType pml5_index() const noexcept { return pt_index(5); }

  [[nodiscard]] constexpr bool in_range(VirtualAddress base, std::size_t size) const noexcept {
    return m_address >= base.m_address && (m_address - base.m_address) < size;
  }

  [[nodiscard]] constexpr auto checked_add(std::size_t bytes) const noexcept
      -> std::optional<VirtualAddress> {
    if (bytes > std::numeric_limits<ValueType>::max() - m_address) [[unlikely]] {
      return std::nullopt;
    }

    return VirtualAddress{m_address + bytes};
  }

  [[nodiscard]] friend constexpr auto operator<=>(VirtualAddress,
                                                  VirtualAddress) noexcept = default;

  [[nodiscard]] friend constexpr VirtualAddress operator+(VirtualAddress addr,
                                                          OffsetType offset) noexcept {
    return VirtualAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr VirtualAddress operator+(OffsetType offset,
                                                          VirtualAddress addr) noexcept {
    return VirtualAddress{addr.m_address + static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr VirtualAddress operator-(VirtualAddress addr,
                                                          OffsetType offset) noexcept {
    return VirtualAddress{addr.m_address - static_cast<ValueType>(offset)};
  }

  [[nodiscard]] friend constexpr OffsetType operator-(VirtualAddress lhs,
                                                      VirtualAddress rhs) noexcept {
    return static_cast<OffsetType>(lhs.m_address - rhs.m_address);
  }

  [[nodiscard]] friend constexpr VirtualAddress operator&(VirtualAddress addr,
                                                          ValueType mask) noexcept {
    return VirtualAddress{addr.m_address & mask};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr VirtualAddress align_down(ValueType alignment) const noexcept {
    return VirtualAddress{klib::maths::align_down(m_address, alignment)};
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr VirtualAddress align_up(ValueType alignment) const noexcept {
    return VirtualAddress{klib::maths::align_up(m_address, alignment)};
  }

  [[nodiscard]] constexpr std::optional<VirtualAddress> align_up_checked(
      ValueType alignment) const noexcept {
    if (auto aligned = klib::maths::align_up_checked(m_address, alignment)) {
      return VirtualAddress{*aligned};
    }

    return std::nullopt;
  }

  // Requires: alignment is a power of two.
  [[nodiscard]] constexpr bool is_aligned(ValueType alignment) const noexcept {
    return klib::maths::is_aligned(m_address, alignment);
  }

  constexpr VirtualAddress& operator+=(OffsetType size) noexcept {
    m_address += static_cast<ValueType>(size);
    return *this;
  }

  constexpr VirtualAddress& operator-=(OffsetType size) noexcept {
    m_address -= static_cast<ValueType>(size);
    return *this;
  }
};

class DirectMap {
  inline static std::uintptr_t s_hhdm_base{0};
  inline static std::size_t s_hhdm_size{0};

 public:
  static void initialize(std::uintptr_t base, std::size_t size = 0) noexcept {
    s_hhdm_base = base;
    s_hhdm_size = size;
  }

  [[nodiscard]] static bool is_initialized() noexcept { return s_hhdm_base != 0; }
  [[nodiscard]] static std::uintptr_t base() noexcept { return s_hhdm_base; }
  [[nodiscard]] static std::size_t size() noexcept { return s_hhdm_size; }

  [[nodiscard]] static bool contains(VirtualAddress addr) noexcept {
    if (s_hhdm_base == 0 || addr.value() < s_hhdm_base) {
      return false;
    }

    return s_hhdm_size == 0 || (addr.value() - s_hhdm_base) < s_hhdm_size;
  }

  [[nodiscard]] static VirtualAddress phys_to_virt(PhysicalAddress addr) noexcept {
    return VirtualAddress{addr.value() + s_hhdm_base};
  }

  template <typename T>
  [[nodiscard]] static T* as(PhysicalAddress addr) noexcept {
    return phys_to_virt(addr).as<T>();
  }

  [[nodiscard]] static std::optional<PhysicalAddress> virt_to_phys(VirtualAddress addr) noexcept {
    if (!contains(addr)) [[unlikely]] {
      return std::nullopt;
    }

    return PhysicalAddress{addr.value() - s_hhdm_base};
  }
};
}  // namespace kernel::memory

export namespace klib {
template <>
struct formatter<kernel::memory::PhysicalAddress> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const kernel::memory::PhysicalAddress& address,
                               const FormatSpec& spec) noexcept {
    FormatSpec hex_spec = spec;
    hex_spec.base = 16;
    hex_spec.alt_form = true;
    formatter<std::uintptr_t>::format(buf, address.value(), hex_spec);
  }
};

template <>
struct formatter<kernel::memory::VirtualAddress> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const kernel::memory::VirtualAddress& address,
                               const FormatSpec& spec) noexcept {
    FormatSpec hex_spec = spec;
    hex_spec.base = 16;
    hex_spec.alt_form = true;
    formatter<std::uintptr_t>::format(buf, address.value(), hex_spec);
  }
};
}  // namespace klib

export namespace kernel::memory {
using ::erebus::abi::PAGE_SHIFT_1GB;
using ::erebus::abi::PAGE_SHIFT_2MB;
using ::erebus::abi::PAGE_SHIFT_4KB;
using ::erebus::abi::PAGE_SIZE;
using ::erebus::abi::PAGE_SIZE_1GB;
using ::erebus::abi::PAGE_SIZE_2MB;

void initialize();
}  // namespace kernel::memory

export namespace kernel {
inline constexpr std::size_t KSTACK_SIZE = 4 * memory::PAGE_SIZE;
}  // namespace kernel

export namespace kernel::memory::pmm {
struct DaemonStats {
  std::uint64_t reclaim_passes;
  std::uint64_t pages_reclaimed;  // From the CPU caches and the shrinkers together.
  std::uint64_t compaction_passes;
};

// Requires: the scheduler runs on every CPU and the heap works. Called once.
void initialize_daemons() noexcept;
void wake_compaction_daemon(std::uint32_t node_id, std::uint8_t order) noexcept;
void wake_reclaim_daemon(std::uint32_t node_id) noexcept;
[[nodiscard]] DaemonStats daemon_stats(std::uint32_t node_id) noexcept;
}  // namespace kernel::memory::pmm

export namespace kernel::memory {
class Quota {
 public:
  [[nodiscard]] static constexpr std::size_t root_limit_for(std::size_t total_bytes) noexcept {
    return total_bytes / 4 * 3;
  }

  [[nodiscard]] static constexpr std::size_t tree_limit_for(std::size_t total_bytes) noexcept {
    return total_bytes / 2;
  }

  // Requires: parent, if there is one, comes with a reference for this to keep.
  Quota(std::size_t limit, Quota* parent) noexcept : m_limit(limit), m_parent(parent) {}

  Quota(const Quota&) = delete;
  Quota& operator=(const Quota&) = delete;

  [[nodiscard]] static Quota* create(std::size_t limit, Quota* parent = nullptr) noexcept;
  static void initialize_root() noexcept;
  [[nodiscard]] static Quota* root() noexcept;
  [[nodiscard]] static Quota* create_tree() noexcept;

  // Requires: the caller has one.
  void retain() noexcept { m_refs.fetch_add(1, std::memory_order_relaxed); }
  void release() noexcept;

  [[nodiscard]] std::expected<void, Error> charge(std::size_t bytes) noexcept;

  // Requires: that much was charged and not given back yet.
  void uncharge(std::size_t bytes) noexcept;

  [[nodiscard]] std::size_t used() const noexcept { return m_used.load(std::memory_order_relaxed); }
  [[nodiscard]] std::size_t limit() const noexcept { return m_limit; }
  [[nodiscard]] Quota* parent() const noexcept { return m_parent; }

 private:
  [[nodiscard]] bool charge_here(std::size_t bytes) noexcept;
  void uncharge_here(std::size_t bytes) noexcept;

  const std::size_t m_limit;
  Quota* m_parent;  // With a reference.
  std::atomic<std::size_t> m_used{0};
  std::atomic<std::uint32_t> m_refs{1};
};

class QuotaRef {
  Quota* m_quota{nullptr};

 public:
  constexpr QuotaRef() noexcept = default;

  [[nodiscard]] static QuotaRef adopt(Quota* quota) noexcept {
    QuotaRef ref;
    ref.m_quota = quota;
    return ref;
  }

  // Requires: the caller has one.
  [[nodiscard]] static QuotaRef share(Quota* quota) noexcept {
    if (quota != nullptr) {
      quota->retain();
    }

    return adopt(quota);
  }

  QuotaRef(QuotaRef&& other) noexcept : m_quota(std::exchange(other.m_quota, nullptr)) {}

  QuotaRef& operator=(QuotaRef&& other) noexcept {
    if (this != &other) {
      reset();
      m_quota = std::exchange(other.m_quota, nullptr);
    }

    return *this;
  }

  QuotaRef(const QuotaRef&) = delete;
  QuotaRef& operator=(const QuotaRef&) = delete;

  ~QuotaRef() noexcept { reset(); }

  void reset() noexcept {
    if (Quota* quota = std::exchange(m_quota, nullptr)) {
      quota->release();
    }
  }

  [[nodiscard]] Quota* get() const noexcept { return m_quota; }
};

class QuotaCharge {
 public:
  constexpr QuotaCharge() noexcept = default;

  [[nodiscard]] static std::expected<QuotaCharge, Error> take(Quota* quota,
                                                              std::size_t bytes) noexcept;

  QuotaCharge(QuotaCharge&& other) noexcept
      : m_quota(std::move(other.m_quota)),
        m_bytes(other.m_bytes.exchange(0, std::memory_order_relaxed)) {}

  QuotaCharge& operator=(QuotaCharge&& other) noexcept {
    if (this != &other) {
      reset();
      m_quota = std::move(other.m_quota);
      m_bytes.store(other.m_bytes.exchange(0, std::memory_order_relaxed),
                    std::memory_order_relaxed);
    }

    return *this;
  }

  QuotaCharge(const QuotaCharge&) = delete;
  QuotaCharge& operator=(const QuotaCharge&) = delete;

  ~QuotaCharge() noexcept { reset(); }

  [[nodiscard]] std::expected<void, Error> grow(std::size_t bytes) noexcept;
  void shrink(std::size_t bytes) noexcept;
  void reset() noexcept;

  [[nodiscard]] Quota* quota() const noexcept { return m_quota.get(); }
  [[nodiscard]] std::size_t bytes() const noexcept {
    return m_bytes.load(std::memory_order_relaxed);
  }

 private:
  QuotaRef m_quota;
  std::atomic<std::size_t> m_bytes{0};
};
}  // namespace kernel::memory

export namespace kernel::memory::vmm {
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

export namespace kernel::memory::vmm {
enum class PageSize : std::uint8_t {
  Size4K = 1,
  Size2M = 2,
  Size1G = 3,
};

[[nodiscard]] constexpr std::uint8_t get_page_order(PageSize size) noexcept {
  return static_cast<std::uint8_t>((std::to_underlying(size) - 1) * 9);
}

[[nodiscard]] constexpr std::size_t get_page_bytes(PageSize size) noexcept {
  return PAGE_SIZE << get_page_order(size);
}

enum class AccessFlags : std::uint32_t {
  None = 0,
  Read = 1 << 0,
  Write = 1 << 1,
  Execute = 1 << 2,
  User = 1 << 3,
  Global = 1 << 4,
  Shared = 1 << 5,
  CopyOnWrite = 1 << 6,
  Swapped = 1 << 7,  // Page is evicted
  Accessed = 1 << 8,
  Dirty = 1 << 9,
  Mmio = 1 << 10,  // Device memory; callers pick an uncached CacheMode
  Stack = 1 << 11,
  Populate = 1 << 12,  // Fault the whole range in at allocation time
};
}  // namespace kernel::memory::vmm

export template <>
struct erebus::enable_bitmask_ops<kernel::memory::vmm::AccessFlags> : std::true_type {};

export namespace kernel::memory::vmm {
constexpr bool has_flag(AccessFlags flags, AccessFlags flag) noexcept {
  return erebus::has_all_flags(flags, flag);
}

inline constexpr AccessFlags PROTECTION_FLAGS =
    AccessFlags::Read | AccessFlags::Write | AccessFlags::Execute;

using ::erebus::abi::CacheMode;

class PTEntry {
  std::uint64_t m_data;

 public:
  constexpr explicit PTEntry(std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  operator std::uint64_t() const noexcept { return m_data; }

  BF_BIT_RW(present, 0)
  BF_BIT_RW(rw, 1)
  BF_BIT_RW(user, 2)
  BF_BIT_RW(pwt, 3)
  BF_BIT_RW(pcd, 4)
  BF_BIT_RW(accessed, 5)
  BF_BIT_RW(dirty, 6)

  BF_BIT_RW(pat_4k, 7)  // 4 KiB leaf only
  BF_BIT_RW(huge, 7)    // PDE/PDPTE only
  BF_BIT_RW(global, 8)
  BF_BIT_RW(cow, 9)       // Software: write must copy the frame first
  BF_BIT_RW(shared, 10)   // Software: mapped in multiple address spaces
  BF_BIT_RW(swapped, 11)  // Software: evicted, the frame field holds a swap slot

  BF_BIT_RW(pat_large, 12)  // 2 MiB / 1 GiB leaf only

  // Frame numbers; the field used depends on the size of the leaf (or 4 KiB for a directory).
  BF_RW(std::uint64_t, pfn_4k, 12, 40)
  BF_RW(std::uint64_t, pfn_2m, 21, 31)
  BF_RW(std::uint64_t, pfn_1g, 30, 22)

  BF_RW(std::uint8_t, avl_high, 52, 6)
  BF_BIT_RW(stack, 58)              // Software: stack memory
  BF_RW(std::uint8_t, pkey, 59, 4)  // Protection key (PKRU)
  BF_BIT_RW(nx, 63)                 // No-execute
};
}  // namespace kernel::memory::vmm

export namespace kernel::memory::vmm {
struct PageTableEntry {
 private:
  std::uint64_t m_raw{0};

  [[nodiscard]] std::atomic_ref<std::uint64_t> atomic() noexcept { return std::atomic_ref{m_raw}; }
  [[nodiscard]] std::atomic_ref<const std::uint64_t> atomic() const noexcept {
    return std::atomic_ref{m_raw};
  }

 public:
  constexpr PageTableEntry() noexcept = default;
  constexpr explicit PageTableEntry(std::uint64_t raw) noexcept : m_raw{raw} {}

  [[nodiscard]] PTEntry load(std::memory_order order = std::memory_order_acquire) const noexcept {
    return PTEntry{atomic().load(order)};
  }

  void store(PTEntry schema, std::memory_order order = std::memory_order_release) noexcept {
    atomic().store(schema, order);
  }

  [[nodiscard]] bool cas(PTEntry& expected, const PTEntry& desired,
                         std::memory_order success = std::memory_order_acq_rel,
                         std::memory_order failure = std::memory_order_acquire) noexcept {
    std::uint64_t expected_raw = expected;
    bool result = atomic().compare_exchange_strong(expected_raw, desired, success, failure);

    expected = PTEntry{expected_raw};
    return result;
  }

  void clear(std::memory_order order = std::memory_order_release) noexcept {
    atomic().store(0, order);
  }

  [[nodiscard]] bool is_present() const noexcept {
    return load(std::memory_order_relaxed).get_present() == 1;
  }

  [[nodiscard]] bool is_cow() const noexcept {
    return load(std::memory_order_relaxed).get_cow() == 1;
  }

  [[nodiscard]] bool is_swapped() const noexcept {
    return load(std::memory_order_relaxed).get_swapped() == 1;
  }

  [[nodiscard]] bool is_huge() const noexcept { return load(std::memory_order_relaxed).get_huge(); }

  [[nodiscard]] std::optional<PhysicalAddress> extract_address(
      PageSize context_size) const noexcept {
    PTEntry schema = load(std::memory_order_relaxed);

    if (schema.get_swapped() == 1) {
      return std::nullopt;
    }

    switch (context_size) {
      case PageSize::Size4K:
        return PhysicalAddress{schema.get_pfn_4k() << PAGE_SHIFT_4KB};
      case PageSize::Size2M:
        return PhysicalAddress{schema.get_pfn_2m() << PAGE_SHIFT_2MB};
      case PageSize::Size1G:
        return PhysicalAddress{schema.get_pfn_1g() << PAGE_SHIFT_1GB};
    }

    std::unreachable();
  }

  [[nodiscard]] static constexpr PTEntry build_directory(PhysicalAddress table_phys,
                                                         bool user) noexcept {
    return PTEntry{}.with_present().with_rw().with_user(user).with_pfn_4k(table_phys.value() >>
                                                                          PAGE_SHIFT_4KB);
  }

  [[nodiscard]] static PTEntry build_schema(PhysicalAddress phys, AccessFlags flags,
                                            CacheMode cache, PageSize size,
                                            std::uint8_t pkey = 0) noexcept {
    // Matches the PAT layout programmed by initialize_hw(): index = PAT*4 + PCD*2 + PWT.
    static constexpr std::array<std::uint8_t, 6> CACHE_PAT_BITS = {0, 1, 2, 3, 4, 5};
    std::uint8_t cache_bits = CACHE_PAT_BITS[static_cast<std::size_t>(cache)];
    bool pwt = (cache_bits & 1u) != 0;
    bool pcd = (cache_bits & 2u) != 0;
    bool pat = (cache_bits & 4u) != 0;
    bool cow = has_flag(flags, AccessFlags::CopyOnWrite);

    PTEntry entry{};
    entry.set_present(!has_flag(flags, AccessFlags::Swapped));
    entry.set_rw(has_flag(flags, AccessFlags::Write) && !cow);
    entry.set_user(has_flag(flags, AccessFlags::User));
    entry.set_global(has_flag(flags, AccessFlags::Global));
    entry.set_cow(cow);
    entry.set_shared(has_flag(flags, AccessFlags::Shared));
    entry.set_swapped(has_flag(flags, AccessFlags::Swapped));
    entry.set_stack(has_flag(flags, AccessFlags::Stack));
    entry.set_pkey(pkey & g_paging_features.pkey_mask);
    entry.set_pwt(pwt);
    entry.set_pcd(pcd);

    if (size == PageSize::Size4K) {
      entry.set_pat_4k(pat);
      entry.set_pfn_4k(phys.value() >> PAGE_SHIFT_4KB);
    } else if (size == PageSize::Size2M) {
      entry.set_huge(true);
      entry.set_pat_large(pat);
      entry.set_pfn_2m(phys.value() >> PAGE_SHIFT_2MB);
    } else {
      entry.set_huge(true);
      entry.set_pat_large(pat);
      entry.set_pfn_1g(phys.value() >> PAGE_SHIFT_1GB);
    }

    // Without EFER.NXE bit 63 is reserved and setting it faults.
    std::uint64_t nx_bit = has_flag(flags, AccessFlags::Execute) ? 0 : g_paging_features.nx_mask;
    return PTEntry{entry.raw() | nx_bit};
  }
};
}  // namespace kernel::memory::vmm

export namespace kernel::memory::vmm::rmap {
struct Avoid {
  PhysicalAddress start{};
  std::size_t bytes{0};

  [[nodiscard]] constexpr bool overlaps(PhysicalAddress at, std::size_t length) const noexcept {
    return bytes != 0 && at.value() < start.value() + bytes && start.value() < at.value() + length;
  }
};

// Requires: the caller is not in a read section.
[[nodiscard]] std::expected<PhysicalAddress, Error> migrate(PhysicalAddress frame,
                                                            Avoid avoid = {}) noexcept;
[[nodiscard]] std::expected<void, Error> pin(PhysicalAddress frame) noexcept;
[[nodiscard]] std::expected<std::size_t, Error> count_mappings(PhysicalAddress frame) noexcept;
void initialize() noexcept;
}  // namespace kernel::memory::vmm::rmap

export namespace kernel::utils {
[[noreturn, gnu::cold, gnu::noinline]] void assertion_failed(
    const char* condition, std::source_location where = std::source_location::current()) noexcept;
}  // namespace kernel::utils
