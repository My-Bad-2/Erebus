#pragma once

#include <cstddef>
#include <cstdint>

#include "utils/rcu/rcu_ptr.hpp"

namespace kernel::memory {
class Shrinker {
 public:
  using Callback = std::size_t (*)(std::uint32_t node_id, void* context) noexcept;

  constexpr Shrinker(const Callback callback, void* context) noexcept
      : m_callback(callback), m_context(context) {}

  Shrinker(const Shrinker&) = delete;
  Shrinker& operator=(const Shrinker&) = delete;

 private:
  friend void register_shrinker(Shrinker& shrinker) noexcept;
  friend void unregister_shrinker(const Shrinker& shrinker) noexcept;
  friend std::size_t run_shrinkers(std::uint32_t node_id) noexcept;

  Callback m_callback;
  void* m_context;

  // The next one in the registry. Walks follow it without a lock, so one that was taken off keeps
  // pointing on to the rest until unregister_shrinker() is done waiting.
  utils::rcu::Ptr<Shrinker> m_next{};
};

void register_shrinker(Shrinker& shrinker) noexcept;

// Requires: the caller can sleep, and is not a shrinker: a walk would be waiting for itself.
void unregister_shrinker(const Shrinker& shrinker) noexcept;

// Requires: the calling thread can sleep.
std::size_t run_shrinkers(std::uint32_t node_id) noexcept;
}  // namespace kernel::memory
