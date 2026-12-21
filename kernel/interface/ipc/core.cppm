module;

#include <macros/assert.hpp>
#include <macros/bitfield.hpp>

export module erebus.kernel:ipc_core;

export import erebus.api;
export import erebus.base;
export import erebus.containers;
import std;
export import :base;
export import :heap_rcu;
export import :pmm;
export import :vma;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
export import :sched_sync;

export namespace kernel::core::ipc {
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
    [[maybe_unused]] std::uint32_t previous = m_refs.fetch_add(1, std::memory_order_relaxed);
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
    [[maybe_unused]] std::uint32_t previous = m_refs.fetch_sub(1, std::memory_order_acq_rel);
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
    auto raw = reinterpret_cast<std::uintptr_t>(object);
    auto sign_extended = static_cast<std::uint64_t>(static_cast<std::int64_t>(raw << 16) >> 16);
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
    std::uint64_t bits = get_ptr_bits();
    if (bits == 0) [[unlikely]] {
      return nullptr;
    }

    auto address = static_cast<std::uint64_t>(static_cast<std::int64_t>(bits << 20) >> 16);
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

export namespace kernel::core::ipc {
struct alignas(32) CapSlot {
  std::atomic<std::uint64_t> header{0};
  std::atomic<std::uint64_t> badge{0};
  std::atomic<std::uint64_t> epoch{0};  // See CapObject::epoch().
  std::atomic<std::uint16_t> generation{0};
};
static_assert(sizeof(CapSlot) == 32);

struct alignas(std::hardware_destructive_interference_size) CapTableNode {
  static constexpr std::uint32_t SLOTS = 256;
  static constexpr std::uint32_t WORDS = SLOTS / 64;

  std::array<CapSlot, SLOTS> slots{};
  // Separate cache line so slot allocations/empties do not false-share with lookup reads on
  // slots[0..1].
  alignas(std::hardware_destructive_interference_size)
      std::array<std::uint64_t, WORDS> used{};  // Under the CSpace's lock. Taken slots are set.
};

class alignas(std::hardware_destructive_interference_size) CSpace final
    : public TypedCapObject<CSpace, CapType::CSpace> {
 public:
  static constexpr std::uint32_t NODE_BITS = 8;
  static constexpr std::uint32_t SLOTS_PER_NODE = CapTableNode::SLOTS;
  static constexpr std::uint32_t MAX_NODES = 256;
  static constexpr std::uint32_t MAX_CAPACITY = MAX_NODES * SLOTS_PER_NODE;

  constexpr CSpace() noexcept = default;

  ~CSpace() noexcept;

  static void initialize_cache() noexcept;

  [[nodiscard]] std::uint32_t active_count() const noexcept {
    return m_active.load(std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] std::expected<CapEntry, Error> lookup(
      CapId id, const utils::rcu::ReadGuard& rcu,
      CapRights required = CapRights::None) const noexcept {
    auto res = lookup_with_epoch(id, rcu, required);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    return res->entry;
  }

  template <typename T>
  [[nodiscard]] std::expected<Held<T>, Error> acquire(
      CapId id, CapRights required = CapRights::None) const noexcept {
    utils::rcu::ReadGuard rcu;
    auto entry = lookup(id, rcu, required);
    if (!entry) [[unlikely]] {
      return std::unexpected(entry.error());
    }

    if (entry->type() != T::TYPE) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    T* object = entry->as<T>();
    if (!object->try_add_ref()) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    return Held<T>{.object = CapRef<T>::adopt(object),
                   .rights = entry->rights(),
                   .flags = entry->flags(),
                   .badge = entry->badge};
  }

  [[nodiscard]] std::expected<CapId, Error> insert(CapObject& object, CapRights rights,
                                                   CapFlags flags = CapFlags::Original,
                                                   std::uint64_t badge = 0) noexcept;

  [[nodiscard]] std::expected<CapId, Error> mint(CapId src, CSpace& dest, CapRights rights,
                                                 std::uint64_t badge = 0,
                                                 CapFlags extra = CapFlags::None) const noexcept;

  [[nodiscard]] std::expected<CapId, Error> mint_with_mask(CapId src, CSpace& dest, CapRights mask,
                                                           std::uint64_t badge = 0) const noexcept;
  [[nodiscard]] std::expected<CapId, Error> copy(CapId src, CSpace& dest,
                                                 CapRights mask = CapRights::All) const noexcept;
  [[nodiscard]] std::expected<CapId, Error> move(CapId src, CSpace& dest) noexcept;
  [[nodiscard]] std::expected<void, Error> remove(CapId id) noexcept;
  [[nodiscard]] std::expected<std::uint32_t, Error> revoke(CapId id) noexcept;

  template <typename T>
  [[nodiscard]] std::expected<Held<T>, Error> consume(
      CapId id, CapRights required = CapRights::None) noexcept {
    auto taken = take_one_shot(id, T::TYPE, required);
    if (!taken) [[unlikely]] {
      return std::unexpected(taken.error());
    }

    return Held<T>{
        .object = CapRef<T>::adopt(static_cast<T*>(taken->object())),
        .rights = taken->rights(),
        .flags = taken->flags(),
        .badge = taken->badge,
    };
  }

  void clear() noexcept;

  // Requires: dest is new and empty, and nothing else uses it until this returns.
  [[nodiscard]] std::expected<void, Error> copy_into(CSpace& dest) const noexcept;

 private:
  // A slot taken under the lock but not filled in yet.
  struct Reservation {
    CapTableNode* node;
    std::uint32_t slot;
    std::uint16_t generation;
    std::uint32_t index;
  };

  struct LookupResult {
    CapEntry entry;
    std::uint64_t epoch;
  };

  [[nodiscard, gnu::always_inline]] std::expected<LookupResult, Error> lookup_with_epoch(
      CapId id, [[maybe_unused]] const utils::rcu::ReadGuard& rcu,
      CapRights required = CapRights::None) const noexcept {
    std::uint32_t index = id.get_index();
    std::uint16_t generation = id.get_generation();
    if (index == 0 || index >= MAX_CAPACITY || generation == 0) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    const CapTableNode* node = m_nodes[index >> NODE_BITS].load(rcu);
    if (node == nullptr) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    std::uint32_t i = index & (SLOTS_PER_NODE - 1);
    const CapSlot& slot = node->slots[i];
    std::uint64_t raw = slot.header.load(std::memory_order_acquire);
    CapHeader header{raw};
    if (header.is_null() || header.get_gen_low() != (generation & 0xFu) ||
        slot.generation.load(std::memory_order_relaxed) != generation) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    std::uint64_t badge = slot.badge.load(std::memory_order_relaxed);
    std::uint64_t epoch = slot.epoch.load(std::memory_order_relaxed);

    // Re-check header and generation together so an ABA slot reuse cannot slip past the fence.
    std::atomic_thread_fence(std::memory_order_acquire);
    if (slot.header.load(std::memory_order_relaxed) != raw ||
        slot.generation.load(std::memory_order_relaxed) != generation) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    if (!has_cap_flag(header.get_flags(), CapFlags::Original) && epoch != header.object()->epoch())
        [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    if (!has_rights(header.get_rights(), required)) [[unlikely]] {
      return std::unexpected(Error::AccessDenied);
    }

    return LookupResult{.entry = CapEntry{.header = header, .badge = badge}, .epoch = epoch};
  }

  // What a slot held, once emptied: the slot's reference and capability go to whoever emptied it.
  struct Taken {
    CapHeader header;
    std::uint64_t badge;
    std::uint64_t epoch;
  };

  [[nodiscard]] std::expected<CapId, Error> mint_masked(CapId src, CSpace& dest, CapRights rights,
                                                        bool mask_rights, std::uint64_t badge,
                                                        CapFlags extra) const noexcept;
  [[nodiscard]] std::expected<Reservation, Error> reserve_locked() noexcept;
  void unreserve_locked(const Reservation& reservation) noexcept;
  void publish_locked(const Reservation& reservation, CapType type, CapRights rights,
                      CapFlags flags, std::uint64_t badge, std::uint64_t epoch,
                      const CapObject* object) noexcept;
  [[nodiscard]] std::expected<Taken, Error> take_locked(CapId id,
                                                        bool allow_revoked = false) noexcept;
  void empty_slot_locked(CapTableNode& node, std::uint32_t slot) noexcept;

  // Copies node n into dest, which has every node before it already. Both locks are held.
  [[nodiscard]] Error copy_node_locked(std::uint32_t n, CSpace& dest) const noexcept;

  [[nodiscard]] std::expected<CapEntry, Error> take_one_shot(CapId id, CapType type,
                                                             CapRights required) noexcept;

  // Lookup-hot m_nodes comes first so writers mutating m_lock/m_active do not contend with
  // concurrent RCU lookups.
  std::array<utils::rcu::Ptr<CapTableNode>, MAX_NODES> m_nodes{};

  alignas(std::hardware_destructive_interference_size) mutable utils::QSpinlock m_lock{};
  bool m_cleared{false};
  std::uint32_t m_node_count{0};
  std::array<std::uint64_t, MAX_NODES / 64> m_room{};
  std::atomic<std::uint32_t> m_active{0};
};
}  // namespace kernel::core::ipc

export namespace kernel::core::ipc {
using ::erebus::abi::IpcBuffer;
using ::erebus::abi::Message;
using ::erebus::abi::MsgFlags;
using ::erebus::abi::MsgTag;
using CapTransferItem = ::erebus::abi::CapTransfer;

[[nodiscard]] constexpr bool has_msg_flag(MsgFlags flags, MsgFlags test) noexcept {
  return erebus::has_all_flags(flags, test);
}
}  // namespace kernel::core::ipc

export namespace kernel::core::ipc {
class Endpoint;
class Notification;
class Reply;
class ThreadCap;

enum class IpcWait : std::uint8_t {
  Idle,           // Not in one.
  Sending,        // Queued on an endpoint, with a message to give.
  Receiving,      // Queued on an endpoint, waiting for one.
  Matched,        // Taken off the queue by a partner, which is moving the message.
  AwaitingReply,  // Its call is through, and the answer has not come yet.
  Done,           // Over. The result says how.
};

class ThreadIpcContext {
 public:
  explicit ThreadIpcContext(CSpace* cspace = nullptr, IpcBuffer* buffer = nullptr) noexcept;
  ThreadIpcContext(sched::Thread* thread, CSpace* cspace, IpcBuffer* buffer) noexcept;
  ~ThreadIpcContext() noexcept;

  ThreadIpcContext(const ThreadIpcContext&) = delete;
  ThreadIpcContext& operator=(const ThreadIpcContext&) = delete;

  [[nodiscard]] sched::Thread* thread() const noexcept { return m_thread; }

  // The ThreadCap this context is part of; null for one a kernel thread keeps on its stack.
  [[nodiscard]] ThreadCap* owner() const noexcept { return m_owner; }
  [[nodiscard]] CSpace* cspace() const noexcept { return m_cspace.get(); }
  [[nodiscard]] IpcBuffer* buffer() const noexcept { return m_buffer; }
  [[nodiscard]] Notification* bound_notification() const noexcept {
    Notification* bound = m_bound.load(std::memory_order_acquire);
    return bound == abandoned_sentinel() ? nullptr : bound;
  }

  [[nodiscard]] bool has_caller() const noexcept { return m_reply_to != nullptr; }
  void set_cspace(CSpace* cspace) noexcept;
  void abandon() noexcept;
  [[nodiscard]] memory::VirtualAddress user_buffer() const noexcept { return m_user_buffer; }

  // Requires: called by the thread itself, outside any IPC operation, as IPC reads buffer() from
  // other threads while this one is in one.
  void set_user_buffer(memory::VirtualAddress address) noexcept {
    m_user_buffer = address;
    m_buffer = address.is_null() ? nullptr : m_kernel_buffer;
  }

 private:
  friend class Endpoint;
  friend class Notification;
  friend class Reply;
  friend class ThreadCap;

  sched::Thread* m_thread;
  ThreadCap* m_owner{nullptr};
  CapRef<CSpace> m_cspace;
  IpcBuffer* m_buffer;         // What IPC uses: m_kernel_buffer, or null.
  IpcBuffer* m_kernel_buffer;  // The kernel's, whether IPC may use it at the moment or not.
  memory::VirtualAddress m_user_buffer{};

  // A caller's side of a call.
  Message* m_reply_buffer{nullptr};
  bool m_reply_may_grant{false};  // Its capability had GrantReply.

  // A receiver's side: the call it got and has not answered yet. Its own, but for the reply that
  // fails it if the context goes. Holds a reference to the caller's ThreadCap (hold_caller()).
  ThreadIpcContext* m_reply_to{nullptr};

  // Its thread gave up a call on its way out, and whoever has the call may still point here, so
  // it must never start another operation (see Endpoint::give_up()).
  bool m_gave_up{false};

  // With a reference. Set via CAS and cleared under the notification's lock; ABANDONED once dead.
  [[nodiscard]] static Notification* abandoned_sentinel() noexcept {
    return reinterpret_cast<Notification*>(std::uintptr_t{1});
  }

  std::atomic<Notification*> m_bound{nullptr};

  // Partner-handoff and queue fields kept on a second cache line so remote delivery does not
  // bounce the owner's thread/CSpace/buffer metadata.
  alignas(std::hardware_destructive_interference_size) std::atomic<IpcWait> m_wait{IpcWait::Idle};
  Error m_result{Error::Success};
  bool m_is_call{false};
  CapRights m_rights{CapRights::None};  // A sender's rights on the endpoint.
  std::uint64_t m_badge{0};             // A sender's badge, from its capability.

  // While queued on an endpoint, under its lock.
  Endpoint* m_queued_on{nullptr};
  ThreadIpcContext* m_prev{nullptr};
  ThreadIpcContext* m_next{nullptr};
  const Message* m_outgoing{nullptr};  // A sender's message.
  Message* m_incoming{nullptr};        // A receiver's place for one.
};

class alignas(std::hardware_destructive_interference_size) Endpoint final
    : public TypedCapObject<Endpoint, CapType::Endpoint> {
 public:
  constexpr Endpoint() noexcept = default;
  ~Endpoint() noexcept;

  [[nodiscard]] std::expected<void, Error> send(ThreadIpcContext& ctx, const Message& message,
                                                std::uint64_t badge, CapRights rights) noexcept;

  [[nodiscard]] std::expected<void, Error> try_send(ThreadIpcContext& ctx, const Message& message,
                                                    std::uint64_t badge, CapRights rights) noexcept;

  [[nodiscard]] std::expected<void, Error> call(ThreadIpcContext& ctx, const Message& request,
                                                Message& reply, std::uint64_t badge,
                                                CapRights rights) noexcept;

  [[nodiscard]] std::expected<void, Error> recv(ThreadIpcContext& ctx, Message& message,
                                                CapRights rights) noexcept;

  [[nodiscard]] std::expected<void, Error> try_recv(ThreadIpcContext& ctx, Message& message,
                                                    CapRights rights) noexcept;

  // sync: the caller is about to block (reply_recv()), see finish().
  [[nodiscard]] static std::expected<void, Error> reply(ThreadIpcContext& ctx,
                                                        const Message& message,
                                                        bool sync = false) noexcept;

  [[nodiscard]] std::expected<void, Error> reply_recv(ThreadIpcContext& ctx, const Message& reply,
                                                      Message& next, CapRights rights) noexcept;

  [[nodiscard]] static std::expected<CapId, Error> save_reply(ThreadIpcContext& ctx) noexcept;

  [[nodiscard]] static std::expected<void, Error> reply_with(const ThreadIpcContext& ctx,
                                                             CapId reply,
                                                             const Message& message) noexcept;

  [[nodiscard]] std::uint64_t delivered() const noexcept {
    return __atomic_load_n(&m_delivered, __ATOMIC_RELAXED);
  }

  void on_unreachable() noexcept;

 private:
  friend class Notification;
  friend class Reply;
  friend class ThreadIpcContext;

  [[nodiscard]] std::expected<void, Error> send_impl(ThreadIpcContext& ctx, const Message& message,
                                                     std::uint64_t badge, CapRights rights,
                                                     bool wait) noexcept;
  // partner: see wait_done().
  [[nodiscard]] std::expected<void, Error> recv_impl(ThreadIpcContext& ctx, Message& message,
                                                     CapRights rights, bool wait,
                                                     sched::Thread* partner = nullptr) noexcept;

  void push_locked(ThreadIpcContext& ctx) noexcept;
  [[nodiscard]] ThreadIpcContext* pop_locked() noexcept;
  void unlink_locked(ThreadIpcContext& ctx) noexcept;

  // Takes a receiver out of the queue for a bound notification, if no sender got to it first.
  [[nodiscard]] bool leave_for_notification(ThreadIpcContext& ctx) noexcept;

  // Ends ctx's wait for a thread told to exit, unless a partner took the operation over first.
  [[nodiscard]] bool give_up(ThreadIpcContext& ctx) noexcept;

  // Whoever keeps a caller to answer keeps the caller's ThreadCap too, where the context lives:
  // its thread may give up the call and go (give_up()). Taken while the caller can't leave.
  static void hold_caller(const ThreadIpcContext& caller) noexcept;
  static void release_caller(ThreadCap* owner) noexcept;

  // Takes over a call waiting for its answer. False if its thread gave up: nobody waits any more.
  [[nodiscard]] static bool claim_caller(ThreadIpcContext& caller) noexcept;

  // Waits for the context's operation to be over. Returns its result. partner, retained: a thread
  // whose operation this one just finished (publish()). It gets the CPU straight away when this
  // one blocks (Scheduler::hand_over_to()), and is woken, once, whatever happens.
  [[nodiscard]] Error wait_done(ThreadIpcContext& ctx, Message* notification_into,
                                sched::Thread* partner = nullptr) noexcept;

  // Moves a message, with its capabilities, from sender to receiver.
  static void deliver(const ThreadIpcContext& sender, const Message& message, std::uint64_t badge,
                      bool may_grant, bool is_call, const ThreadIpcContext& receiver,
                      Message& into) noexcept;

  // Ends ctx's wait with result and wakes its thread. sync: the caller blocks right after, on what
  // that thread does next, which lets the thread have the caller's CPU (Scheduler::wake()).
  static void finish(ThreadIpcContext& ctx, Error result, bool sync = false) noexcept;

  // finish(), without the wakeup: returns the thread, retained, for the caller to hand its CPU to
  // (wait_done()) or to wake.
  [[nodiscard]] static sched::Thread* publish(ThreadIpcContext& ctx, Error result) noexcept;

  // reply(), without the wakeup: the caller's thread as publish() returns it.
  [[nodiscard]] static std::expected<sched::Thread*, Error> answer(ThreadIpcContext& ctx,
                                                                   const Message& message) noexcept;

  // Fails the call ctx received and did not answer.
  static void drop_caller(ThreadIpcContext& ctx) noexcept;

  utils::QSpinlock m_lock{};
  ThreadIpcContext* m_head{nullptr};
  ThreadIpcContext* m_tail{nullptr};
  bool m_senders_queued{false};  // What the queue holds, when it holds anything.
  bool m_closed{false};
  std::uint64_t m_delivered{0};
};

class alignas(16) Reply final : public TypedCapObject<Reply, CapType::Reply> {
 public:
  explicit Reply(ThreadIpcContext& caller) noexcept : m_caller(&caller) {}
  ~Reply() noexcept;

  [[nodiscard]] std::expected<void, Error> answer(const ThreadIpcContext& ctx,
                                                  const Message& message) noexcept;

  void detach() noexcept;

 private:
  utils::QSpinlock m_lock{};
  ThreadIpcContext* m_caller;
};
}  // namespace kernel::core::ipc

export namespace kernel::core::ipc {
[[nodiscard]] std::expected<void, Error> send(ThreadIpcContext& ctx, CapId endpoint,
                                              const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> try_send(ThreadIpcContext& ctx, CapId endpoint,
                                                  const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> call(ThreadIpcContext& ctx, CapId endpoint,
                                              const Message& request, Message& reply) noexcept;

[[nodiscard]] std::expected<void, Error> recv(ThreadIpcContext& ctx, CapId endpoint,
                                              Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> try_recv(ThreadIpcContext& ctx, CapId endpoint,
                                                  Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> reply(ThreadIpcContext& ctx,
                                               const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> reply_recv(ThreadIpcContext& ctx, CapId endpoint,
                                                    const Message& reply, Message& next) noexcept;

[[nodiscard]] std::expected<CapId, Error> save_reply(ThreadIpcContext& ctx) noexcept;

[[nodiscard]] std::expected<void, Error> reply_with(const ThreadIpcContext& ctx, CapId reply,
                                                    const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> signal(const ThreadIpcContext& ctx,
                                                CapId notification) noexcept;

[[nodiscard]] std::expected<std::uint64_t, Error> wait(const ThreadIpcContext& ctx,
                                                       CapId notification) noexcept;

[[nodiscard]] std::expected<std::uint64_t, Error> wait_for(const ThreadIpcContext& ctx,
                                                           CapId notification,
                                                           klib::Duration timeout) noexcept;

[[nodiscard]] std::expected<std::uint64_t, Error> poll(const ThreadIpcContext& ctx,
                                                       CapId notification) noexcept;
}  // namespace kernel::core::ipc

export namespace kernel::core::ipc {
class ThreadIpcContext;

class alignas(std::hardware_destructive_interference_size) Notification final
    : public TypedCapObject<Notification, CapType::Notification> {
 public:
  constexpr Notification() noexcept = default;
  ~Notification() noexcept;

  void signal(std::uint64_t bits) noexcept;

  [[nodiscard]] std::uint64_t poll() noexcept {
    return m_word.exchange(0, std::memory_order_acq_rel);
  }

  [[nodiscard]] std::uint64_t peek() const noexcept {
    return m_word.load(std::memory_order_seq_cst);
  }

  // Requires: the caller can sleep.
  [[nodiscard]] std::expected<std::uint64_t, Error> wait() noexcept;
  [[nodiscard]] std::expected<std::uint64_t, Error> wait_for(klib::Duration timeout) noexcept;

  [[nodiscard]] std::expected<void, Error> bind(ThreadIpcContext& ctx) noexcept;
  void unbind(ThreadIpcContext& ctx) noexcept;

  void on_unreachable() noexcept;

 private:
  void pass_on_if_killed(bool killed) noexcept;

  std::atomic<std::uint64_t> m_word{0};
  std::atomic<bool> m_closed{false};
  sched::WaitQueue m_waiters{};

  utils::QSpinlock m_lock{};  // For the binding. Signals take it from interrupt handlers.
  std::atomic<ThreadIpcContext*> m_bound{nullptr};
};
}  // namespace kernel::core::ipc

export namespace kernel::core::ipc {
template <typename T>
concept SharedRingMessage =
    klib::RingQueable<T> && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

template <SharedRingMessage Req, SharedRingMessage Resp, std::size_t Capacity = 64>
struct alignas(std::hardware_destructive_interference_size) SharedIoRing {
  klib::MpscRingBuffer<Req, Capacity, false> sq{};
  klib::MpscRingBuffer<Resp, Capacity, false> cq{};

  alignas(std::hardware_destructive_interference_size) std::atomic<bool> driver_needs_wakeup{false};
  alignas(std::hardware_destructive_interference_size) std::atomic<bool> client_needs_wakeup{false};

  SharedIoRing() noexcept = default;

  [[nodiscard]] bool submit(const Req& request, Notification* doorbell = nullptr,
                            std::uint64_t badge = 1) noexcept {
    return put(sq, request, driver_needs_wakeup, doorbell, badge);
  }

  [[nodiscard]] bool complete(const Resp& response, Notification* doorbell = nullptr,
                              std::uint64_t badge = 1) noexcept {
    return put(cq, response, client_needs_wakeup, doorbell, badge);
  }

  [[nodiscard]] std::expected<void, Error> next_request(Req& out, Notification& doorbell) noexcept {
    return take(sq, out, driver_needs_wakeup, doorbell);
  }

  [[nodiscard]] std::expected<void, Error> next_response(Resp& out,
                                                         Notification& doorbell) noexcept {
    return take(cq, out, client_needs_wakeup, doorbell);
  }

  [[nodiscard]] bool try_next_request(Req& out) noexcept { return sq.try_dequeue(out); }
  [[nodiscard]] bool try_next_response(Resp& out) noexcept { return cq.try_dequeue(out); }

  // Arms the wakeup flag for a caller that will wait on a multiplexed Notification.
  // Returns true if an item arrived while arming (so the caller should drain instead of sleeping).
  [[nodiscard]] bool arm_driver_wakeup(Req& out) noexcept {
    return arm(sq, out, driver_needs_wakeup);
  }

  [[nodiscard]] bool arm_client_wakeup(Resp& out) noexcept {
    return arm(cq, out, client_needs_wakeup);
  }

  void disarm_driver_wakeup() noexcept {
    driver_needs_wakeup.store(false, std::memory_order_relaxed);
  }

  void disarm_client_wakeup() noexcept {
    client_needs_wakeup.store(false, std::memory_order_relaxed);
  }

 private:
  template <typename Queue, typename T>
  [[nodiscard]] static bool put(Queue& queue, const T& item, std::atomic<bool>& sleeper,
                                Notification* doorbell, std::uint64_t badge) noexcept {
    if (!queue.try_enqueue(item)) [[unlikely]] {
      return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (doorbell != nullptr && sleeper.load(std::memory_order_relaxed)) {
      doorbell->signal(badge);
    }

    return true;
  }

  template <typename Queue, typename T>
  [[nodiscard]] static std::expected<void, Error> take(Queue& queue, T& out,
                                                       std::atomic<bool>& sleeper,
                                                       Notification& doorbell) noexcept {
    while (!queue.try_dequeue(out)) {
      sleeper.store(true, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_seq_cst);

      // Once more, now that the other side would ring: what it put in before it looked is here.
      if (queue.try_dequeue(out)) {
        sleeper.store(false, std::memory_order_relaxed);
        return {};
      }

      auto rung = doorbell.wait();
      sleeper.store(false, std::memory_order_relaxed);
      if (!rung) [[unlikely]] {
        return std::unexpected(rung.error());
      }
    }

    return {};
  }

  template <typename Queue, typename T>
  [[nodiscard]] static bool arm(Queue& queue, T& out, std::atomic<bool>& sleeper) noexcept {
    sleeper.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (queue.try_dequeue(out)) {
      sleeper.store(false, std::memory_order_relaxed);
      return true;
    }

    return false;
  }
};
}  // namespace kernel::core::ipc
