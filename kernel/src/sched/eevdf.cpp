#include "sched/eevdf.hpp"

#include <algorithm>

#include "utils/assert.hpp"

namespace kernel::sched {
namespace {
// `divq` handles 128-by-64 division in one instruction whenever quotient < 2^64.
[[nodiscard, gnu::always_inline]] std::uint64_t div128_by_64(const __uint128_t num,
                                                             const std::uint64_t den) noexcept {
  const auto hi = static_cast<std::uint64_t>(num >> 64);
  if (hi < den) [[likely]] {
    auto lo = static_cast<std::uint64_t>(num);
    std::uint64_t rem;
    asm("divq %[d]" : "+a"(lo), "=d"(rem) : "d"(hi), [d] "rm"(den) : "cc");
    return lo;
  }

  return static_cast<std::uint64_t>(num / den);
}
}  // namespace

std::uint64_t EevdfQueue::virtual_time() const noexcept {
  if (m_total_weight == 0) {
    return m_last_virtual_time;
  }

  return div128_by_64(m_weighted_vruntime, m_total_weight);
}

// vruntime <= V with V written out and multiplied through, which needs no division and has no
// rounding to get wrong: the lowest virtual runtime on a queue is always eligible, exactly.
bool EevdfQueue::is_eligible_at(std::uint64_t vruntime) const noexcept {
  return static_cast<__uint128_t>(m_total_weight) * vruntime <= m_weighted_vruntime;
}

bool EevdfQueue::is_eligible(const Entity& entity) const noexcept {
  return is_eligible_at(entity.m_vruntime);
}

void EevdfQueue::account_join(const Entity& entity) noexcept {
  m_weighted_vruntime += static_cast<__uint128_t>(entity.m_weight) * entity.m_vruntime;
  m_total_weight += entity.m_weight;
}

void EevdfQueue::account_leave(Entity& entity) noexcept {
  const std::uint64_t now = virtual_time();
  const __int128 limit = entity.to_virtual(MAX_LAG_SLICES * entity.m_slice_ns);
  const auto lag = static_cast<__int128>(now) - static_cast<__int128>(entity.m_vruntime);

  entity.m_vlag = static_cast<std::int64_t>(std::clamp(lag, -limit, limit));
  m_weighted_vruntime -= static_cast<__uint128_t>(entity.m_weight) * entity.m_vruntime;
  m_total_weight -= entity.m_weight;
  m_last_virtual_time = now;
}

void EevdfQueue::place(Entity& entity) noexcept {
  const std::uint64_t now = virtual_time();

  if (m_total_weight == 0 || entity.m_vlag == 0) {
    entity.m_vruntime = now;
  } else {
    // Joining drags V towards the newcomer, which would shrink the very lag being restored. Scaling
    // the lag up by (W + w) / W leaves it with exactly what it had once it is in the average.
    const std::uint64_t magnitude = entity.m_vlag < 0 ? -static_cast<std::uint64_t>(entity.m_vlag)
                                                      : static_cast<std::uint64_t>(entity.m_vlag);
    const auto numer = static_cast<__uint128_t>(magnitude) * (m_total_weight + entity.m_weight);
    const std::uint64_t lag = static_cast<std::uint64_t>(numer >> 64) >= m_total_weight
                                  ? ~std::uint64_t{0}
                                  : div128_by_64(numer, m_total_weight);

    if (entity.m_vlag < 0) {
      entity.m_vruntime = lag > ~std::uint64_t{0} - now ? ~std::uint64_t{0} : now + lag;
    } else {
      entity.m_vruntime = now - std::min(now, lag);
    }
  }

  const std::uint64_t slice = entity.to_virtual(entity.m_slice_ns);
  entity.m_vdeadline =
      slice > ~std::uint64_t{0} - entity.m_vruntime ? ~std::uint64_t{0} : entity.m_vruntime + slice;
  account_join(entity);
}

void EevdfQueue::enqueue(Entity& entity) noexcept {
  KASSERT(!entity.is_queued() && &entity != m_current);

  place(entity);
  insert_tree(entity);
  ++m_queued;
}

bool EevdfQueue::enqueue_as_current(Entity& entity) noexcept {
  KASSERT(m_current == nullptr && !entity.is_queued());

  place(entity);
  if (is_eligible(entity)) {
    m_current = &entity;
    return true;
  }

  insert_tree(entity);
  ++m_queued;
  return false;
}

void EevdfQueue::dequeue(Entity& entity) noexcept {
  KASSERT(entity.is_queued());

  erase_tree(entity);
  --m_queued;
  account_leave(entity);
}

void EevdfQueue::set_current(Entity& entity) noexcept {
  KASSERT(m_current == nullptr && entity.is_queued());

  erase_tree(entity);
  --m_queued;
  m_current = &entity;
}

void EevdfQueue::requeue_current() noexcept {
  KASSERT(m_current != nullptr);

  insert_tree(*m_current);
  ++m_queued;
  m_current = nullptr;
}

void EevdfQueue::retire_current() noexcept {
  KASSERT(m_current != nullptr);

  account_leave(*m_current);
  m_current = nullptr;
}

bool EevdfQueue::charge(std::uint64_t delta_ns) noexcept {
  if (m_current == nullptr) {
    return false;
  }

  Entity& entity = *m_current;
  const std::uint64_t delta = entity.to_virtual(delta_ns);
  entity.m_vruntime += delta;
  m_weighted_vruntime += static_cast<__uint128_t>(entity.m_weight) * delta;

  if (entity.m_vruntime < entity.m_vdeadline) {
    return false;
  }

  entity.m_vdeadline = entity.m_vruntime + entity.to_virtual(entity.m_slice_ns);
  return true;
}

void EevdfQueue::yield_current() const noexcept {
  if (m_current != nullptr) {
    m_current->m_vdeadline += m_current->to_virtual(m_current->m_slice_ns);
  }
}

// Keeps w * (V - v), what the entity is owed: v' = V - (V - v) * w / w'. Both sum(w * v) and W
// then change by (w' - w) * V and (w' - w), so V stays put and nobody's eligibility changes.
void EevdfQueue::reweight(Entity& entity, const std::uint32_t weight) noexcept {
  KASSERT(entity.is_queued() || &entity == m_current);

  const bool queued = entity.is_queued();
  if (queued) {
    erase_tree(entity);
  }

  const std::uint64_t now = virtual_time();
  const std::uint32_t old_weight = entity.m_weight;

  m_weighted_vruntime -= static_cast<__uint128_t>(old_weight) * entity.m_vruntime;
  m_total_weight -= old_weight;

  const auto old_lag = static_cast<__int128>(now) - entity.m_vruntime;
  const auto old_left = static_cast<__int128>(entity.m_vdeadline) - entity.m_vruntime;

  entity.set_weight(weight);

  const __int128 lag = old_lag * old_weight / entity.m_weight;
  const __int128 left = old_left * old_weight / entity.m_weight;
  const __int128 vruntime = static_cast<__int128>(now) - lag;

  constexpr __int128 U64_MAX = ~std::uint64_t{0};
  entity.m_vruntime = static_cast<std::uint64_t>(std::clamp<__int128>(vruntime, 0, U64_MAX));
  const auto deadline = static_cast<__int128>(entity.m_vruntime) + left;
  entity.m_vdeadline = static_cast<std::uint64_t>(std::clamp<__int128>(deadline, 0, U64_MAX));

  account_join(entity);
  if (queued) {
    insert_tree(entity);
  }
}

Entity* EevdfQueue::pick() noexcept {
  Entity* best = nullptr;

  if (m_leftmost != nullptr && is_eligible(*m_leftmost)) [[likely]] {
    best = m_leftmost;
  } else {
    // Walk down for the leftmost eligible node. Skip any left subtree whose min vruntime > V.
    for (Entity* node = m_tree.root(); node != nullptr;) {
      const Entity* left = Tree::left(*node);
      if (left != nullptr && is_eligible_at(left->m_subtree_min_vruntime)) {
        node = Tree::left(*node);
      } else if (is_eligible(*node)) {
        best = node;
        break;
      } else {
        node = Tree::right(*node);
      }
    }
  }

  if (m_current == nullptr) {
    KASSERT(best != nullptr || m_tree.empty());
    return best;
  }

  // Ties go to the current one: switching for no reason is never free.
  if (best == nullptr || (is_eligible(*m_current) && m_current->m_vdeadline <= best->m_vdeadline)) {
    return m_current;
  }

  return best;
}

bool EevdfQueue::preempts_current(const Entity& entity) const noexcept {
  return m_current != nullptr && is_eligible(entity) && entity.m_vdeadline < m_current->m_vdeadline;
}

std::uint64_t EevdfQueue::slice_left_ns() const noexcept {
  if (m_current == nullptr) {
    return 0;
  }

  const Entity& entity = *m_current;
  if (entity.m_vruntime >= entity.m_vdeadline) {
    return 0;
  }

  // A yield can push a deadline further than one slice away.
  return std::min(entity.to_real(entity.m_vdeadline - entity.m_vruntime), entity.m_slice_ns);
}

bool EevdfQueue::TreeTraits::update(Entity& entity) noexcept {
  std::uint64_t lowest = entity.m_vruntime;

  for (const Entity* child : {Tree::left(entity), Tree::right(entity)}) {
    if (child != nullptr) {
      lowest = std::min(lowest, child->m_subtree_min_vruntime);
    }
  }

  const bool changed = lowest != entity.m_subtree_min_vruntime;
  entity.m_subtree_min_vruntime = lowest;
  return changed;
}

bool EevdfQueue::is_consistent() const noexcept {
  if (!m_tree.is_consistent() || m_leftmost != m_tree.first()) {
    return false;
  }

  std::uint32_t count = 0;
  __uint128_t weighted = 0;
  std::uint64_t weight = 0;

  for (const Entity* entity = m_tree.first(); entity != nullptr; entity = Tree::next(*entity)) {
    std::uint64_t lowest = entity->m_vruntime;
    for (const Entity* child : {Tree::left(*entity), Tree::right(*entity)}) {
      if (child != nullptr) {
        lowest = std::min(lowest, child->m_subtree_min_vruntime);
      }
    }

    if (entity->m_subtree_min_vruntime != lowest) {
      return false;
    }

    ++count;
    weighted += static_cast<__uint128_t>(entity->m_weight) * entity->m_vruntime;
    weight += entity->m_weight;
  }

  if (m_current != nullptr) {
    weighted += static_cast<__uint128_t>(m_current->m_weight) * m_current->m_vruntime;
    weight += m_current->m_weight;
  }

  return count == m_queued && weighted == m_weighted_vruntime && weight == m_total_weight;
}
}  // namespace kernel::sched
