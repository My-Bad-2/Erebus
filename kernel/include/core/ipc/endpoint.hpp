#pragma once

#include <atomic>
#include <cstdint>
#include <expected>

#include "core/cap.hpp"
#include "core/cspace.hpp"
#include "core/errors.hpp"
#include "core/ipc/message.hpp"
#include "memory/address.hpp"
#include "sched/thread.hpp"
#include "utils/lock.hpp"

namespace kernel::core::ipc {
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
    Notification* const bound = m_bound.load(std::memory_order_acquire);
    return bound == abandoned_sentinel() ? nullptr : bound;
  }

  [[nodiscard]] bool has_caller() const noexcept { return m_reply_to != nullptr; }
  void set_cspace(CSpace* cspace) noexcept;
  void abandon() noexcept;
  [[nodiscard]] memory::VirtualAddress user_buffer() const noexcept { return m_user_buffer; }

  // Requires: called by the thread itself, outside any IPC operation, as IPC reads buffer() from
  // other threads while this one is in one.
  void set_user_buffer(const memory::VirtualAddress address) noexcept {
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
