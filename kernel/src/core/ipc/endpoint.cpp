#include "core/ipc/endpoint.hpp"

#include <algorithm>
#include <utility>

#include "core/ipc/notification.hpp"
#include "core/ipc/object_cap.hpp"
#include "hal/smp/percpu.hpp"
#include "proc/process.hpp"
#include "sched/scheduler.hpp"
#include "utils/assert.hpp"

namespace kernel::core::ipc {
namespace {
using Guard = utils::PreemptGuard<utils::QSpinlock>;

// The bits of ctx's bound notification, taken if explicitly asked, or just looked at. Whoever binds
// may be another thread, so the notification is only looked at in a read section.
[[nodiscard]] std::uint64_t bound_bits(const ThreadIpcContext& ctx, bool take) noexcept {
  const utils::rcu::ReadGuard rcu;
  Notification* bound = ctx.bound_notification();
  if (bound == nullptr) {
    return 0;
  }

  return take ? bound->poll() : bound->peek();
}

// One capability copy/mint from sender's CSpace to receiver's.
[[nodiscard]] std::expected<CapId, Error> copy_or_mint(const CSpace& from, CSpace& to,
                                                       const CapTransferItem& item) noexcept {
  if (item.new_badge != 0) {
    CapRights masked;
    {
      const utils::rcu::ReadGuard rcu;
      const auto entry = from.lookup(item.src_cap, rcu);
      if (!entry) [[unlikely]] {
        return std::unexpected(entry.error());
      }

      masked = entry->rights() & item.rights_mask;
    }

    return from.mint(item.src_cap, to, masked, item.new_badge);
  }

  return from.copy(item.src_cap, to, item.rights_mask);
}
}  // namespace

ThreadIpcContext::ThreadIpcContext(CSpace* cspace, IpcBuffer* buffer) noexcept
    : ThreadIpcContext(sched::current(), cspace, buffer) {}

ThreadIpcContext::ThreadIpcContext(sched::Thread* thread, CSpace* cspace,
                                   IpcBuffer* buffer) noexcept
    : m_thread(thread),
      m_cspace(CapRef<CSpace>::share(cspace)),
      m_buffer(buffer),
      m_kernel_buffer(buffer) {}

ThreadIpcContext::~ThreadIpcContext() noexcept {
  KASSERT(m_queued_on == nullptr);
  abandon();
}

void ThreadIpcContext::abandon() noexcept {
  Endpoint::drop_caller(*this);

  Notification* bound = m_bound.exchange(abandoned_sentinel(), std::memory_order_acq_rel);
  if (bound != nullptr && bound != abandoned_sentinel()) {
    bound->unbind(*this);
  }

  // Drop the CSpace reference once the thread is dead; otherwise a ThreadCap stored in its own
  // CSpace forms a cycle that prevents CSpace::clear() from ever running on process exit.
  m_cspace.reset();
}

void ThreadIpcContext::set_cspace(CSpace* cspace) noexcept {
  m_cspace = CapRef<CSpace>::share(cspace);
}

Endpoint::~Endpoint() noexcept {
  // Every waiter holds a reference, so nobody can be left.
  KASSERT(m_head == nullptr);
}

void Endpoint::push_locked(ThreadIpcContext& ctx) noexcept {
  KASSERT(ctx.m_queued_on == nullptr);
  ctx.m_queued_on = this;
  ctx.m_next = nullptr;
  ctx.m_prev = m_tail;
  (m_tail != nullptr ? m_tail->m_next : m_head) = &ctx;
  m_tail = &ctx;
}

void Endpoint::unlink_locked(ThreadIpcContext& ctx) noexcept {
  KASSERT(ctx.m_queued_on == this);

  if (ctx.m_prev != nullptr) {
    ctx.m_prev->m_next = ctx.m_next;
  } else {
    m_head = ctx.m_next;
  }

  if (ctx.m_next != nullptr) {
    ctx.m_next->m_prev = ctx.m_prev;
  } else {
    m_tail = ctx.m_prev;
  }

  ctx.m_prev = nullptr;
  ctx.m_next = nullptr;
  ctx.m_queued_on = nullptr;
}

ThreadIpcContext* Endpoint::pop_locked() noexcept {
  ThreadIpcContext* ctx = m_head;
  if (ctx != nullptr) {
    unlink_locked(*ctx);
  }

  return ctx;
}

void Endpoint::finish(ThreadIpcContext& ctx, Error result, bool sync) noexcept {
  // Only an operation someone took over ends this way, and only once.
  KASSERT(ctx.m_wait.load(std::memory_order_relaxed) == IpcWait::Matched ||
          ctx.m_wait.load(std::memory_order_relaxed) == IpcWait::AwaitingReply);
  KASSERT(ctx.m_queued_on == nullptr);

  // The thread is kept until it is woken: once it sees Done it may return and be gone.
  hw::percpu::preempt_disable();
  sched::WakeList wakes;
  wakes.add(*ctx.m_thread);
  ctx.m_result = result;
  ctx.m_wait.store(IpcWait::Done, std::memory_order_seq_cst);
  wakes.wake_all(sync);
  hw::percpu::preempt_enable();
}

sched::Thread* Endpoint::publish(ThreadIpcContext& ctx, const Error result) noexcept {
  KASSERT(ctx.m_wait.load(std::memory_order_relaxed) == IpcWait::Matched ||
          ctx.m_wait.load(std::memory_order_relaxed) == IpcWait::AwaitingReply);
  KASSERT(ctx.m_queued_on == nullptr);

  // Kept until it's woken, as finish() keeps it: once it sees Done it may return and be gone.
  sched::Thread* thread = ctx.m_thread;
  thread->retain();
  ctx.m_result = result;
  ctx.m_wait.store(IpcWait::Done, std::memory_order_seq_cst);
  return thread;
}

namespace {
void wake_partner(sched::Thread*& partner) noexcept {
  if (sched::Thread* thread = std::exchange(partner, nullptr)) {
    (void)sched::Scheduler::wake(thread, true);
    thread->release();
  }
}
}  // namespace

void Endpoint::drop_caller(ThreadIpcContext& ctx) noexcept {
  if (ThreadIpcContext* caller = std::exchange(ctx.m_reply_to, nullptr)) {
    ThreadCap* owner = caller->m_owner;
    if (claim_caller(*caller)) {
      finish(*caller, Error::NotFound);
    }

    release_caller(owner);
  }
}

void Endpoint::hold_caller(const ThreadIpcContext& caller) noexcept {
  if (caller.m_owner != nullptr) {
    caller.m_owner->add_ref();
  }
}

void Endpoint::release_caller(ThreadCap* owner) noexcept {
  if (owner != nullptr) {
    owner->release_ref();
  }
}

bool Endpoint::claim_caller(ThreadIpcContext& caller) noexcept {
  auto expected = IpcWait::AwaitingReply;
  return caller.m_wait.compare_exchange_strong(expected, IpcWait::Matched,
                                               std::memory_order_seq_cst);
}

void Endpoint::deliver(const ThreadIpcContext& sender, const Message& message, std::uint64_t badge,
                       bool may_grant, bool is_call, const ThreadIpcContext& receiver,
                       Message& into) noexcept {
  into.tag = message.tag;
  into.badge = badge;
  into.regs = message.regs;
  into.tag.set_flags(is_call ? MsgFlags::ReplyRequired : MsgFlags::None);

  // The words past the registers, as far as both sides have room for them.
  std::uint8_t length = std::min(message.tag.get_length(), MsgTag::MAX_TOTAL_WORDS);
  if (length > MsgTag::MAX_INLINE_WORDS) {
    if (sender.m_buffer != nullptr && receiver.m_buffer != nullptr) {
      std::copy_n(sender.m_buffer->overflow_words.begin(), length - MsgTag::MAX_INLINE_WORDS,
                  receiver.m_buffer->overflow_words.begin());
    } else {
      length = MsgTag::MAX_INLINE_WORDS;
      into.tag.fail(Error::OutOfBounds);
    }
  }

  into.tag.set_length(length);

  const std::uint8_t caps = std::min(message.tag.get_extra_caps(), MsgTag::MAX_EXTRA_CAPS);
  into.tag.set_extra_caps(caps);
  if (receiver.m_buffer != nullptr) {
    receiver.m_buffer->received_cap_count = 0;
  }

  if (caps == 0) {
    return;
  }

  if (!may_grant || sender.m_buffer == nullptr || receiver.m_buffer == nullptr ||
      sender.cspace() == nullptr || receiver.cspace() == nullptr) [[unlikely]] {
    into.tag.set_extra_caps(0);
    into.tag.fail(Error::AccessDenied);
    return;
  }

  std::array<bool, MsgTag::MAX_EXTRA_CAPS> item_was_moved{};
  std::uint8_t installed = 0;
  auto transfer_err = Error::Success;

  for (std::uint8_t i = 0; i < caps; ++i) {
    const CapTransferItem& item = sender.m_buffer->send_caps[i];
    CapId& slot = receiver.m_buffer->recv_caps[i];
    slot = INVALID_CAP_ID;
    if (item.src_cap.is_null()) {
      continue;
    }

    if (item.move_cap > 1) [[unlikely]] {
      transfer_err = Error::InvalidArgument;
      break;
    }

    const bool move = item.move_cap != 0;
    item_was_moved[i] = move;
    const auto granted = move ? sender.cspace()->move(item.src_cap, *receiver.cspace())
                              : copy_or_mint(*sender.cspace(), *receiver.cspace(), item);
    if (!granted) [[unlikely]] {
      transfer_err = granted.error();
      break;
    }

    slot = *granted;
    ++installed;
  }

  if (transfer_err != Error::Success) [[unlikely]] {
    for (std::uint8_t i = 0; i < caps; ++i) {
      const CapId slot = std::exchange(receiver.m_buffer->recv_caps[i], INVALID_CAP_ID);
      if (slot.is_null()) {
        continue;
      }

      if (item_was_moved[i]) {
        if (!receiver.cspace()->move(slot, *sender.cspace())) {
          (void)receiver.cspace()->remove(slot);
        }
      } else {
        (void)receiver.cspace()->remove(slot);
      }
    }

    into.tag.set_extra_caps(0);
    into.tag.fail(transfer_err);
    receiver.m_buffer->received_cap_count = 0;
    return;
  }

  into.tag.set_extra_caps(installed);
  receiver.m_buffer->received_cap_count = installed;
}

Error Endpoint::wait_done(ThreadIpcContext& ctx, Message* notification_into,
                          sched::Thread* partner) noexcept {
  // A user thread told to exit stops waiting: it never comes back to IPC after that. A context
  // with no ThreadCap is a kernel thread's, which waits it out.
  const sched::KillableWait exit_ends{ctx.m_owner != nullptr};

  auto result = Error::Success;
  while (true) {
    sched::Scheduler::prepare_to_block();

    const IpcWait state = ctx.m_wait.load(std::memory_order_seq_cst);
    if (state == IpcWait::Done) {
      sched::Scheduler::cancel_block();
      result = ctx.m_result;
      break;
    }

    if (exit_ends.killed()) [[unlikely]] {
      sched::Scheduler::cancel_block();
      wake_partner(partner);
      if (state == IpcWait::Matched) {
        // A partner is copying the message. That ends in Done, which wakes the thread, or for a
        // call in AwaitingReply, which doesn't: so no sleeping through it.
        sched::Scheduler::yield();
      } else if (give_up(ctx)) {
        result = Error::InvalidState;
        break;
      }

      continue;
    }

    // A receiver with a bound notification also stops for that, unless a sender got to it.
    if (state == IpcWait::Receiving && notification_into != nullptr && bound_bits(ctx, false)) {
      sched::Scheduler::cancel_block();
      wake_partner(partner);
      if (leave_for_notification(ctx)) {
        const std::uint64_t bits = bound_bits(ctx, true);
        if (bits != 0) {
          *notification_into = Message{};
          notification_into->tag = MsgTag::make(0, 0, 0, MsgFlags::IsAsyncNotification);
          notification_into->badge = bits;
        } else {
          result = Error::WouldBlock;
        }

        break;
      }

      continue;
    }

    // The partner straight onto this CPU, if it was last here (which lets go of it); else woken
    // as close as can be.
    if (sched::Thread* thread = std::exchange(partner, nullptr); thread != nullptr) {
      if (sched::Scheduler::hand_over_to(*thread)) {
        continue;
      }

      (void)sched::Scheduler::wake(thread, true);
      thread->release();
    }

    sched::Scheduler::schedule();
  }

  wake_partner(partner);
  KASSERT(ctx.m_queued_on == nullptr);
  ctx.m_wait.store(IpcWait::Idle, std::memory_order_relaxed);
  return result;
}

bool Endpoint::give_up(ThreadIpcContext& ctx) noexcept {
  // A call that went through waits for its answer: whoever has it finds the caller gone when it
  // tries to answer (claim_caller()).
  auto expected = IpcWait::AwaitingReply;
  if (ctx.m_wait.compare_exchange_strong(expected, IpcWait::Idle, std::memory_order_seq_cst)) {
    ctx.m_gave_up = true;
    return true;
  }

  Guard guard{m_lock};
  if (ctx.m_queued_on != this) {
    return false;  // a partner took it off the queue, and finishes it
  }

  unlink_locked(ctx);
  return true;
}

bool Endpoint::leave_for_notification(ThreadIpcContext& ctx) noexcept {
  Guard guard{m_lock};
  if (ctx.m_wait.load(std::memory_order_relaxed) != IpcWait::Receiving) {
    return false;  // a sender took it off first, and the message is on its way
  }

  unlink_locked(ctx);
  return true;
}

std::expected<void, Error> Endpoint::send_impl(ThreadIpcContext& ctx, const Message& message,
                                               std::uint64_t badge, CapRights rights,
                                               bool wait) noexcept {
  KASSERT(ctx.m_thread == sched::current() && !ctx.m_gave_up);
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  ThreadIpcContext* receiver = nullptr;
  {
    Guard guard{m_lock};
    if (m_closed) [[unlikely]] {
      return std::unexpected(Error::InvalidState);
    }

    if (m_head != nullptr && !m_senders_queued) {
      receiver = pop_locked();
      receiver->m_wait.store(IpcWait::Matched, std::memory_order_relaxed);
      m_delivered.fetch_add(1, std::memory_order_relaxed);
    } else if (!wait) {
      return std::unexpected(Error::WouldBlock);
    } else {
      ctx.m_outgoing = &message;
      ctx.m_badge = badge;
      ctx.m_rights = rights;
      ctx.m_is_call = false;
      ctx.m_result = Error::Success;
      ctx.m_wait.store(IpcWait::Sending, std::memory_order_seq_cst);
      m_senders_queued = true;
      push_locked(ctx);
    }
  }

  if (receiver == nullptr) {
    const Error result = wait_done(ctx, nullptr);
    return result == Error::Success ? std::expected<void, Error>{} : std::unexpected(result);
  }

  // The receiver waits, its buffer untouched, until finish() says it may look.
  deliver(ctx, message, badge, has_rights(rights, CapRights::Grant), false, *receiver,
          *receiver->m_incoming);
  finish(*receiver, Error::Success);
  return {};
}

std::expected<void, Error> Endpoint::send(ThreadIpcContext& ctx, const Message& message,
                                          std::uint64_t badge, CapRights rights) noexcept {
  return send_impl(ctx, message, badge, rights, true);
}

std::expected<void, Error> Endpoint::try_send(ThreadIpcContext& ctx, const Message& message,
                                              std::uint64_t badge, CapRights rights) noexcept {
  return send_impl(ctx, message, badge, rights, false);
}

std::expected<void, Error> Endpoint::call(ThreadIpcContext& ctx, const Message& request,
                                          Message& reply, std::uint64_t badge,
                                          CapRights rights) noexcept {
  KASSERT(ctx.m_thread == sched::current() && !ctx.m_gave_up);
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  ctx.m_reply_buffer = &reply;
  ctx.m_reply_may_grant = has_rights(rights, CapRights::GrantReply);
  ctx.m_result = Error::Success;

  ThreadIpcContext* server = nullptr;
  {
    Guard guard{m_lock};
    if (m_closed) [[unlikely]] {
      return std::unexpected(Error::InvalidState);
    }

    if (m_head != nullptr && !m_senders_queued) {
      server = pop_locked();
      server->m_wait.store(IpcWait::Matched, std::memory_order_relaxed);
      m_delivered.fetch_add(1, std::memory_order_relaxed);

      // Before the server can see the call: it may answer the moment it is woken.
      ctx.m_wait.store(IpcWait::AwaitingReply, std::memory_order_seq_cst);
    } else {
      ctx.m_outgoing = &request;
      ctx.m_badge = badge;
      ctx.m_rights = rights;
      ctx.m_is_call = true;
      ctx.m_wait.store(IpcWait::Sending, std::memory_order_seq_cst);
      m_senders_queued = true;
      push_locked(ctx);
    }
  }

  if (server != nullptr) {
    deliver(ctx, request, badge, has_rights(rights, CapRights::Grant), true, *server,
            *server->m_incoming);
    KASSERT(server->m_reply_to == nullptr);  // recv() let go of any it had
    hold_caller(ctx);
    server->m_reply_to = &ctx;
  }

  // The caller waits for the answer next: the server may as well have its CPU.
  const Error result =
      wait_done(ctx, nullptr, server != nullptr ? publish(*server, Error::Success) : nullptr);
  ctx.m_reply_buffer = nullptr;
  return result == Error::Success ? std::expected<void, Error>{} : std::unexpected(result);
}

std::expected<void, Error> Endpoint::recv_impl(ThreadIpcContext& ctx, Message& message,
                                               CapRights rights, bool wait,
                                               sched::Thread* partner) noexcept {
  KASSERT(ctx.m_thread == sched::current() && !ctx.m_gave_up);
  if (!has_rights(rights, CapRights::Read)) [[unlikely]] {
    wake_partner(partner);
    return std::unexpected(Error::AccessDenied);
  }

  // A call it got and did not answer will not be answered now.
  drop_caller(ctx);

  while (true) {
    const std::uint64_t bits = bound_bits(ctx, true);
    if (bits != 0) {
      wake_partner(partner);
      message = Message{};
      message.tag = MsgTag::make(0, 0, 0, MsgFlags::IsAsyncNotification);
      message.badge = bits;
      return {};
    }

    ThreadIpcContext* sender = nullptr;
    {
      Guard guard{m_lock};
      if (m_closed) [[unlikely]] {
        wake_partner(partner);
        return std::unexpected(Error::InvalidState);
      }

      if (m_head != nullptr && m_senders_queued) {
        sender = pop_locked();
        sender->m_wait.store(IpcWait::Matched, std::memory_order_relaxed);
        m_delivered.fetch_add(1, std::memory_order_relaxed);
      } else if (!wait) {
        wake_partner(partner);
        return std::unexpected(Error::WouldBlock);
      } else {
        ctx.m_incoming = &message;
        ctx.m_result = Error::Success;
        ctx.m_wait.store(IpcWait::Receiving, std::memory_order_seq_cst);
        m_senders_queued = false;
        push_locked(ctx);
      }
    }

    if (sender != nullptr) {
      // Not blocking after all: whoever was answered goes elsewhere.
      wake_partner(partner);

      deliver(*sender, *sender->m_outgoing, sender->m_badge,
              has_rights(sender->m_rights, CapRights::Grant), sender->m_is_call, ctx, message);

      if (sender->m_is_call) {
        // It goes on waiting, now for the answer, which is this thread's to give. Held while it is
        // still Matched, as it can't leave then.
        hold_caller(*sender);
        ctx.m_reply_to = sender;
        sender->m_wait.store(IpcWait::AwaitingReply, std::memory_order_seq_cst);
      } else {
        finish(*sender, Error::Success);
      }

      return {};
    }

    const Error result = wait_done(ctx, &message, partner);
    if (result == Error::WouldBlock) {
      // A racer polled or unbound the notification before leave_for_notification completed.
      partner = nullptr;
      continue;
    }

    return result == Error::Success ? std::expected<void, Error>{} : std::unexpected(result);
  }
}

std::expected<void, Error> Endpoint::recv(ThreadIpcContext& ctx, Message& message,
                                          CapRights rights) noexcept {
  return recv_impl(ctx, message, rights, true);
}

std::expected<void, Error> Endpoint::try_recv(ThreadIpcContext& ctx, Message& message,
                                              CapRights rights) noexcept {
  return recv_impl(ctx, message, rights, false);
}

std::expected<sched::Thread*, Error> Endpoint::answer(ThreadIpcContext& ctx,
                                                      const Message& message) noexcept {
  KASSERT(ctx.m_thread == sched::current());
  ThreadIpcContext* caller = std::exchange(ctx.m_reply_to, nullptr);
  if (caller == nullptr) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  ThreadCap* owner = caller->m_owner;
  if (!claim_caller(*caller)) [[unlikely]] {
    release_caller(owner);
    return std::unexpected(Error::NotFound);  // it gave up on its way out
  }

  deliver(ctx, message, 0, caller->m_reply_may_grant, false, *caller, *caller->m_reply_buffer);
  sched::Thread* thread = publish(*caller, Error::Success);
  release_caller(owner);
  return thread;
}

std::expected<void, Error> Endpoint::reply(ThreadIpcContext& ctx, const Message& message,
                                           const bool sync) noexcept {
  auto answered = answer(ctx, message);
  if (!answered) [[unlikely]] {
    return std::unexpected(answered.error());
  }

  (void)sched::Scheduler::wake(*answered, sync);
  (*answered)->release();
  return {};
}

std::expected<void, Error> Endpoint::reply_recv(ThreadIpcContext& ctx, const Message& reply,
                                                Message& next, CapRights rights) noexcept {
  if (!has_rights(rights, CapRights::Read)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  // With nobody queued, the server blocks in recv() next, and the caller gets its CPU straight
  // away. With callers queued it carries on with the next, and the one answered is better off
  // elsewhere.
  sched::Thread* partner = nullptr;
  if (ctx.m_reply_to != nullptr) {
    bool idle;
    {
      Guard guard{m_lock};
      idle = m_head == nullptr || !m_senders_queued;
    }

    if (idle) {
      partner = answer(ctx, reply).value_or(nullptr);
    } else {
      (void)Endpoint::reply(ctx, reply, false);
    }
  }

  return recv_impl(ctx, next, rights, true, partner);
}

std::expected<CapId, Error> Endpoint::save_reply(ThreadIpcContext& ctx) noexcept {
  KASSERT(ctx.m_thread == sched::current());
  if (ctx.m_reply_to == nullptr || ctx.cspace() == nullptr) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  // It counts against the saver, whose CSpace it sits in until it is used or deleted: a server
  // that saves replies and never gets round to them pays for that itself.
  const proc::Process* process = ctx.m_thread->process();
  auto reply =
      Reply::create_charged(process != nullptr ? process->quota() : nullptr, *ctx.m_reply_to);
  if (!reply) [[unlikely]] {
    return std::unexpected(reply.error());
  }

  const auto id = ctx.cspace()->insert(**reply, CapRights::Write, CapFlags::OneShot);
  if (!id) [[unlikely]] {
    // Still this thread's to answer.
    (*reply)->detach();
    return std::unexpected(id.error());
  }

  ctx.m_reply_to = nullptr;
  return id;
}

std::expected<void, Error> Endpoint::reply_with(const ThreadIpcContext& ctx, CapId reply,
                                                const Message& message) noexcept {
  if (ctx.cspace() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  auto held = ctx.cspace()->consume<Reply>(reply, CapRights::Write);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  return held->object->answer(ctx, message);
}

void Endpoint::on_unreachable() noexcept {
  ThreadIpcContext* waiters;
  {
    Guard guard{m_lock};
    m_closed = true;
    waiters = m_head;
    for (ThreadIpcContext* ctx = m_head; ctx != nullptr; ctx = ctx->m_next) {
      ctx->m_wait.store(IpcWait::Matched, std::memory_order_relaxed);
      ctx->m_queued_on = nullptr;
    }

    m_head = nullptr;
    m_tail = nullptr;
  }

  while (waiters != nullptr) {
    ThreadIpcContext* next = waiters->m_next;
    waiters->m_prev = nullptr;
    waiters->m_next = nullptr;
    finish(*waiters, Error::InvalidState);
    waiters = next;
  }
}

Reply::~Reply() noexcept {
  // Nobody answered, and nobody can now.
  if (m_caller != nullptr) {
    ThreadCap* owner = m_caller->m_owner;
    if (Endpoint::claim_caller(*m_caller)) {
      Endpoint::finish(*m_caller, Error::NotFound);
    }

    Endpoint::release_caller(owner);
  }
}

void Reply::detach() noexcept {
  Guard guard{m_lock};
  m_caller = nullptr;
}

std::expected<void, Error> Reply::answer(const ThreadIpcContext& ctx,
                                         const Message& message) noexcept {
  ThreadIpcContext* caller;
  {
    Guard guard{m_lock};
    caller = std::exchange(m_caller, nullptr);
  }

  if (caller == nullptr) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  ThreadCap* owner = caller->m_owner;
  if (!Endpoint::claim_caller(*caller)) [[unlikely]] {
    Endpoint::release_caller(owner);
    return std::unexpected(Error::NotFound);  // it gave up on its way out
  }

  Endpoint::deliver(ctx, message, 0, caller->m_reply_may_grant, false, *caller,
                    *caller->m_reply_buffer);
  Endpoint::finish(*caller, Error::Success);
  Endpoint::release_caller(owner);
  return {};
}
}  // namespace kernel::core::ipc
