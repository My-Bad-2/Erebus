#pragma once

#include <cstdint>

namespace kernel::memory::pmm {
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
