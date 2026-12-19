#pragma once

#include <atomic>
#include <bit/bitfield.hpp>
#include <cstdint>
#include <erebus/abi.hpp>
#include <expected>
#include <memory>
#include <utility>

#include "core/errors.hpp"
#include "memory/heap.hpp"
#include "memory/quota.hpp"
#include "utils/assert.hpp"

namespace kernel::core::ipc {
using ::erebus::abi::CapFlags;
using ::erebus::abi::CapId;
using ::erebus::abi::CapRights;
using ::erebus::abi::CapType;
using ::erebus::abi::has_rights;

[[nodiscard]] constexpr bool has_cap_flag(CapFlags flags, CapFlags test) noexcept {
  return erebus::has_all_flags(flags, test);
}

inline constexpr CapId INVALID_CAP_ID = CapId::null();

class CSpace;

class alignas(16) CapObject {
 public:
  using Hook = void (*)(CapObject* object) noexcept;

  CapObject(const CapObject&) = delete;
  CapObject& operator=(const CapObject&) = delete;

  [[nodiscard]] constexpr CapType cap_type() const noexcept { return m_type; }

  [[nodiscard]] std::uint32_t ref_count() const noexcept {
    return m_refs.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint32_t cap_count() const noexcept {
    return m_caps.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint64_t epoch() const noexcept {
    return m_epoch.load(std::memory_order_acquire);
  }

  // Requires: the caller has one already.
  void add_ref() noexcept {
    [[maybe_unused]] const std::uint32_t previous = m_refs.fetch_add(1, std::memory_order_relaxed);
    KASSERT(previous > 0);
  }

  [[nodiscard]] bool try_add_ref() noexcept {
    std::uint32_t current = m_refs.load(std::memory_order_relaxed);
    while (current != 0) {
      if (m_refs.compare_exchange_weak(current, current + 1, std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
        return true;
      }
    }

    return false;
  }

  [[gnu::always_inline]] void release_ref() noexcept {
    [[maybe_unused]] const std::uint32_t previous = m_refs.fetch_sub(1, std::memory_order_acq_rel);
    KASSERT(previous > 0);
    if (previous == 1) [[unlikely]] {
      release_ref_slow();
    }
  }

  [[nodiscard]] memory::Quota* charged_to() const noexcept { return m_charge.quota(); }

  [[nodiscard]] std::size_t charged() const noexcept { return m_charge.bytes(); }

 protected:
  constexpr CapObject(CapType type, Hook destroy, Hook unreachable) noexcept
      : m_type(type), m_destroy(destroy), m_unreachable(unreachable) {}

  // Gives back whatever the object was charged, as it is about to be freed.
  ~CapObject() noexcept = default;

  void adopt_charge(memory::QuotaCharge&& charge) noexcept { m_charge = std::move(charge); }

  [[nodiscard]] std::expected<void, Error> charge_more(std::size_t bytes) noexcept {
    return m_charge.grow(bytes);
  }

  void uncharge(std::size_t bytes) noexcept { m_charge.shrink(bytes); }

 private:
  friend class CSpace;
  friend void reclaim_now() noexcept;

  // Slow path when m_refs reaches 0; separated so the inline fast path stays tiny.
  [[gnu::cold]] void release_ref_slow() noexcept;

  // What release_ref() starts: after the grace period, onto the list of dead objects, and the
  // worker that destroys them told.
  static void after_grace_period(void* object) noexcept;

  // A capability slot now names the object. Requires: the slot holds a reference of its own.
  void add_cap() noexcept { m_caps.fetch_add(1, std::memory_order_relaxed); }

  // A slot that named it was cleared. Tells the object if that was the last one.
  void drop_cap() noexcept {
    if (m_caps.fetch_sub(1, std::memory_order_acq_rel) == 1 && m_unreachable != nullptr) {
      m_unreachable(this);
    }
  }

  std::uint64_t bump_epoch() noexcept {
    return m_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
  }

  std::atomic<std::uint32_t> m_refs{1};
  std::atomic<std::uint32_t> m_caps{0};
  std::atomic<std::uint64_t> m_epoch{0};
  CapType m_type;
  Hook m_destroy;
  Hook m_unreachable;
  CapObject* m_next_dead{nullptr};  // On the list of objects waiting to be destroyed.
  memory::QuotaCharge m_charge{};   // What the object takes, for user code that made it.
};

template <typename T>
class [[nodiscard]] CapRef {
  T* m_object{nullptr};

 public:
  constexpr CapRef() noexcept = default;

  [[nodiscard]] static CapRef adopt(T* object) noexcept {
    CapRef ref;
    ref.m_object = object;
    return ref;
  }

  // Requires: the caller has one.
  [[nodiscard]] static CapRef share(T* object) noexcept {
    if (object != nullptr) {
      object->add_ref();
    }

    return adopt(object);
  }

  CapRef(CapRef&& other) noexcept : m_object(std::exchange(other.m_object, nullptr)) {}

  CapRef& operator=(CapRef&& other) noexcept {
    if (this != &other) {
      reset();
      m_object = std::exchange(other.m_object, nullptr);
    }

    return *this;
  }

  CapRef(const CapRef&) = delete;
  CapRef& operator=(const CapRef&) = delete;

  ~CapRef() noexcept { reset(); }

  void reset() noexcept {
    if (T* object = std::exchange(m_object, nullptr)) {
      object->release_ref();
    }
  }

  [[nodiscard]] T* leak() noexcept { return std::exchange(m_object, nullptr); }

  [[nodiscard]] T* get() const noexcept { return m_object; }
  T* operator->() const noexcept { return m_object; }
  T& operator*() const noexcept { return *m_object; }
  explicit operator bool() const noexcept { return m_object != nullptr; }
};

template <typename Derived, CapType TypeTag>
class TypedCapObject : public CapObject {
  static void destroy_thunk(CapObject* base) noexcept {
    auto* self = static_cast<Derived*>(base);
    std::destroy_at(self);
    memory::heap::kfree(self);
  }

  static void unreachable_thunk(CapObject* base) noexcept {
    static_cast<Derived*>(base)->on_unreachable();
  }

  [[nodiscard]] static constexpr Hook unreachable_hook() noexcept {
    if constexpr (requires(Derived& d) { d.on_unreachable(); }) {
      return &unreachable_thunk;
    } else {
      return nullptr;
    }
  }

 protected:
  constexpr TypedCapObject() noexcept : CapObject(TypeTag, &destroy_thunk, unreachable_hook()) {}

 public:
  static constexpr CapType TYPE = TypeTag;

  template <typename... Args>
  [[nodiscard]] static std::expected<CapRef<Derived>, Error> create(Args&&... args) noexcept {
    void* memory = memory::heap::kmalloc(sizeof(Derived), alignof(Derived));
    if (memory == nullptr) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    return CapRef<Derived>::adopt(
        std::construct_at(static_cast<Derived*>(memory), std::forward<Args>(args)...));
  }

  template <typename... Args>
  [[nodiscard]] static std::expected<CapRef<Derived>, Error> create_charged(
      memory::Quota* quota, Args&&... args) noexcept {
    auto charge = memory::QuotaCharge::take(quota, sizeof(Derived));
    if (!charge) [[unlikely]] {
      return std::unexpected(charge.error());
    }

    auto made = create(std::forward<Args>(args)...);
    if (made) [[likely]] {
      (*made)->adopt_charge(std::move(*charge));
    }

    return made;
  }
};

class CapHeader {
  std::uint64_t m_data{0};

  static constexpr std::uint32_t PTR_SHIFT = 4;
  static constexpr std::uint32_t PTR_BITS = 44;

 public:
  constexpr CapHeader() noexcept = default;
  constexpr explicit CapHeader(std::uint64_t raw) noexcept : m_data(raw) {}

  [[nodiscard]] static bool is_representable(const void* object) noexcept {
    const auto raw = reinterpret_cast<std::uintptr_t>(object);
    const auto sign_extended =
        static_cast<std::uint64_t>(static_cast<std::int64_t>(raw << 16) >> 16);
    return (raw & 0xFul) == 0 && sign_extended == raw;
  }

  // Requires: is_representable(object).
  [[nodiscard]] static CapHeader make(CapType type, CapRights rights, CapFlags flags,
                                      std::uint16_t generation, const void* object) noexcept {
    KASSERT(is_representable(object));
    CapHeader header{};
    header.set_type(type);
    header.set_rights(rights);
    header.set_flags(flags);
    header.set_gen_low(static_cast<std::uint8_t>(generation & 0xFu));
    header.set_ptr_bits((reinterpret_cast<std::uintptr_t>(object) >> PTR_SHIFT) &
                        ((std::uint64_t{1} << PTR_BITS) - 1));
    return header;
  }

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }
  [[nodiscard]] constexpr bool is_null() const noexcept { return get_type() == CapType::Null; }

  BF_RW(CapType, type, 0, 4)
  BF_RW(CapRights, rights, 4, 8)
  BF_RW(CapFlags, flags, 12, 4)
  BF_RW(std::uint8_t, gen_low, 16, 4)
  BF_RW(std::uint64_t, ptr_bits, 20, 44)

  [[nodiscard]] CapObject* object() const noexcept {
    const std::uint64_t bits = get_ptr_bits();
    if (bits == 0) [[unlikely]] {
      return nullptr;
    }

    const auto address = static_cast<std::uint64_t>(static_cast<std::int64_t>(bits << 20) >> 16);
    return reinterpret_cast<CapObject*>(address);
  }
};

static_assert(sizeof(CapHeader) == sizeof(std::uint64_t));

struct CapEntry {
  CapHeader header{};
  std::uint64_t badge{0};

  [[nodiscard]] constexpr bool is_valid() const noexcept { return !header.is_null(); }
  [[nodiscard]] constexpr CapType type() const noexcept { return header.get_type(); }
  [[nodiscard]] constexpr CapRights rights() const noexcept { return header.get_rights(); }
  [[nodiscard]] constexpr CapFlags flags() const noexcept { return header.get_flags(); }
  [[nodiscard]] CapObject* object() const noexcept { return header.object(); }

  [[nodiscard]] constexpr bool has(CapRights required) const noexcept {
    return has_rights(rights(), required);
  }

  // Requires: type() is T::TYPE.
  template <typename T>
  [[nodiscard]] T* as() const noexcept {
    KASSERT(type() == T::TYPE);
    return static_cast<T*>(object());
  }
};

template <typename T>
struct Held {
  CapRef<T> object;
  CapRights rights{CapRights::None};
  CapFlags flags{CapFlags::None};
  std::uint64_t badge{0};

  [[nodiscard]] constexpr bool has(CapRights required) const noexcept {
    return has_rights(rights, required);
  }
};

// Requires: the heap and the workqueues work. Called once, at boot.
void initialize() noexcept;

// Requires: the caller can sleep.
void reclaim_now() noexcept;
}  // namespace kernel::core::ipc
