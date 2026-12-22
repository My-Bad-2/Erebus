module erebus.kernel;

import erebus.containers;
import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

// Compaction: empties blocks by moving their pages elsewhere (docs/memory.md).

namespace kernel::memory::pmm {
namespace {
constinit std::atomic<Migrator> g_migrator{nullptr};
constinit sched::Mutex g_evacuation_lock{};

// Rounds of moving and draining before a block that keeps filling up again is given up on.
constexpr int EVACUATION_ROUNDS = 4;

// What a block holds, as far as a look without locks can tell.
struct Census {
  std::uint64_t movable{0};  // Frames in pages of movable VM objects, which may move.
  bool stuck{false};         // Holds something nothing can move: kernel memory, say.
};

// Calls visit(page, flags, frames) for each head in the block. A descriptor that can't be a head
// where it is counts as one frame, which visit tells by comparing frames with the order.
template <typename Visit>
void for_each_head(std::uint64_t first, std::uint8_t order, Visit&& visit) noexcept {
  std::uint64_t end = first + (std::uint64_t{1} << order);
  for (std::uint64_t pfn = first; pfn < end;) {
    Page* page = pfn_to_page(pfn);
    Flags flags{page->flags.load(std::memory_order_acquire)};

    std::uint64_t frames = std::uint64_t{1} << flags.get_order();
    if (!klib::maths::is_aligned(pfn, frames) || pfn + frames > end) {
      frames = 1;
    }

    visit(*page, flags, frames);
    pfn += frames;
  }
}

[[nodiscard]] bool is_head(Flags flags, std::uint64_t frames) noexcept {
  return frames == std::uint64_t{1} << flags.get_order();
}

[[nodiscard]] Census take_census(std::uint64_t first, std::uint8_t order) noexcept {
  Census census;
  for_each_head(first, order, [&](const Page& page, Flags flags, std::uint64_t frames) {
    PageState state = flags.get_state();
    bool movable = flags.get_mobility() == PageMobility::Movable;
    if (state == PageState::Free || state == PageState::Isolated ||
        (page.get_ref() == 0 && movable)) {
      // Free, or will be once the CPU caches are drained.
      return;
    }

    // Kernel memory may keep no count of references (slabs do not), so outside the movable zone
    // no references is no sign of a frame in a CPU's cache.
    if (is_head(flags, frames) && flags.get_object() && movable && page.get_ref() != 0) {
      census.movable += frames;
    } else {
      census.stuck = true;
    }
  });

  return census;
}

// The evacuation of one block, which owns the parts of it that are Isolated.
class Evacuation {
  std::uint64_t m_first;
  std::uint8_t m_order;
  std::uint64_t m_frames;
  PhysicalAddress m_block;
  NumaNode& m_node;
  Migrator m_migrator;
  std::uint64_t m_held{0};  // Frames that are Isolated.

  // Takes a free block in any zone of the node out of circulation.
  void isolate_free(Page& page, Flags flags, std::uint64_t frames) noexcept {
    // Descriptors are written whole, so a free head names a real zone; but this one was read
    // without a lock, and an index is no place to find out otherwise.
    if (flags.get_mobility() > PageMobility::Reclaimable) [[unlikely]] {
      return;
    }

    if (m_node.get_zone(flags.get_mobility()).isolate(&page, flags.get_order())) {
      m_held += frames;
    }
  }

  // Pages on their way out, each with a reference of the evacuation's, moved together.
  struct Batch {
    std::array<Page*, MIGRATION_BATCH> pages{};
    std::array<PhysicalAddress, MIGRATION_BATCH> frames{};
    std::array<Error, MIGRATION_BATCH> results{};
    std::size_t count{0};
    std::size_t bytes{0};
  };

  // Moves what batch holds, and keeps each frame whose page moved.
  // Returns the error that ends the evacuation, or Success to go on.
  [[nodiscard]] Error move(Batch& batch) noexcept {
    if (batch.count == 0) {
      return Error::Success;
    }

    m_migrator(std::span{batch.frames}.first(batch.count),
               std::span{batch.results}.first(batch.count), m_block, m_frames * PAGE_SIZE);

    auto failed = Error::Success;
    for (std::size_t i = 0; i < batch.count; ++i) {
      Page& page = *batch.pages[i];
      std::uint8_t order = page.get_order();

      // A page that moved leaves our reference as the frame's last. Taking it to zero, rather
      // than storing zero, leaves the frame alone if someone scanning it has one for a moment too.
      if (std::uint32_t last = 1;
          batch.results[i] == Error::Success &&
          page.ref_count.compare_exchange_strong(last, 0, std::memory_order_acq_rel)) {
        page.set_state(PageState::Isolated);
        m_held += std::uint64_t{1} << order;
        continue;
      }

      free_pages(batch.frames[i], order);

      // NotFound and WouldBlock say the frame changed, or is moving already: the next round sees.
      Error result = batch.results[i];
      if (failed == Error::Success && result != Error::Success && result != Error::NotFound &&
          result != Error::WouldBlock) {
        failed = result;
      }
    }

    batch.count = 0;
    batch.bytes = 0;
    return failed;
  }

  // Adds the page that starts at page to batch, moving what is there first if it is full.
  [[nodiscard]] Error add(Batch& batch, Page& page, std::uint64_t) noexcept {
    if (!page.try_get_ref()) {
      return Error::Success;  // Freed just now: a drain away from isolated.
    }

    Flags now{page.flags.load(std::memory_order_acquire)};
    std::uint8_t order = now.get_order();
    if (order > m_order || !now.get_object() || now.get_mobility() != PageMobility::Movable) {
      free_pages(page_to_phys(&page), order <= m_order ? order : 0);
      return order > m_order ? Error::InvalidState : Error::Success;
    }

    std::size_t bytes = PAGE_SIZE << order;
    auto failed = Error::Success;
    if (batch.count == MIGRATION_BATCH || batch.bytes + bytes > MIGRATION_BATCH_BYTES) {
      failed = move(batch);
    }

    batch.pages[batch.count] = &page;
    batch.frames[batch.count] = page_to_phys(&page);
    ++batch.count;
    batch.bytes += bytes;
    return failed;
  }

 public:
  Evacuation(std::uint64_t first, std::uint8_t order, NumaNode& node, Migrator migrator) noexcept
      : m_first(first),
        m_order(order),
        m_frames(std::uint64_t{1} << order),
        m_block(PhysicalAddress{first * PAGE_SIZE}),
        m_node(node),
        m_migrator(migrator) {}

  Evacuation(const Evacuation&) = delete;
  Evacuation& operator=(const Evacuation&) = delete;

  // What it holds goes back to the movable zone, piece by piece, unless it got all of it.
  ~Evacuation() noexcept {
    MobilityZone& zone = m_node.get_zone(PageMobility::Movable);
    if (m_held == 0) {
      return;
    }

    if (m_held == m_frames) {
      // In one piece. The heads inside it are interior frames from now on.
      for_each_head(m_first, m_order,
                    [](Page& page, Flags, std::uint64_t) { page.set_state(PageState::Active); });

      zone.release_isolated(pfn_to_page(m_first), m_order);
      return;
    }

    // A piece merges with a buddy given back before it, but never with one still Isolated.
    for_each_head(m_first, m_order, [&](Page& page, Flags flags, std::uint64_t) {
      if (flags.get_state() == PageState::Isolated) {
        zone.release_isolated(&page, flags.get_order());
      }
    });
  }

  // Two looks at every head: one that isolates the free parts, then one that moves the pages.
  // Returns whether the block is the evacuation's now, or the error that ends it.
  [[nodiscard]] std::expected<bool, Error> round() noexcept {
    // Free parts first. Left in the zone they'd be its smallest blocks, the first place the
    // allocator would offer a moving page.
    Error failed = Error::Success;
    bool whole = false;
    for_each_head(m_first, m_order, [&](Page& page, Flags flags, std::uint64_t frames) {
      if (failed != Error::Success || whole || flags.get_state() != PageState::Free) {
        return;
      }

      if (is_head(flags, frames)) {
        isolate_free(page, flags, frames);
      } else if (&page == pfn_to_page(m_first) && flags.get_order() >= m_order && m_held == 0) {
        // The block is part of a larger free one: done if that is the movable zone's, and no
        // business of compaction's if it is another zone's.
        whole = flags.get_mobility() == PageMobility::Movable;
        failed = whole ? Error::Success : Error::InvalidState;
      }
    });

    if (failed != Error::Success) {
      return std::unexpected(failed);
    }

    if (whole) {
      return true;
    }

    Batch batch;
    for_each_head(m_first, m_order, [&](Page& page, Flags flags, std::uint64_t frames) {
      PageState state = flags.get_state();
      if (failed != Error::Success || state == PageState::Free || state == PageState::Isolated) {
        return;  // Free ones that came along since are isolated next round.
      }

      if (page.get_ref() == 0) {
        // A CPU's, or freed since this round's drain. Outside the movable zone it may be kernel
        // memory with no reference count, a slab's, which never frees itself.
        failed =
            flags.get_mobility() == PageMobility::Movable ? Error::Success : Error::InvalidState;
        return;
      }

      bool head = is_head(flags, frames);
      if (!head || !flags.get_object() || flags.get_mobility() != PageMobility::Movable) {
        // Kernel memory, or an allocation larger than the block. A descriptor in the middle of a
        // change looks like that too, but it would not stay that way for long.
        failed = head || flags.get_order() > m_order ? Error::InvalidState : Error::Success;
        return;
      }

      failed = add(batch, page, frames);
    });

    // What is left in the batch moves, whatever happened: it holds references to give back.
    if (Error last = move(batch); failed == Error::Success) {
      failed = last;
    }

    if (failed != Error::Success) {
      return std::unexpected(failed);
    }

    return m_held == m_frames;
  }
};
}  // namespace

void set_migrator(Migrator migrator) noexcept {
  g_migrator.store(migrator, std::memory_order_release);
}

std::expected<void, Error> evacuate_block(PhysicalAddress block, std::uint8_t order) noexcept {
  Migrator migrator = g_migrator.load(std::memory_order_acquire);
  if (migrator == nullptr) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  if (order > MAX_ORDER || !block.is_aligned(PAGE_SIZE << order)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  std::uint64_t first = block.value() / PAGE_SIZE;
  std::uint64_t last = first + (std::uint64_t{1} << order) - 1;
  if (!pfn_valid(first) || !pfn_valid(last)) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  std::uint32_t node_id = pfn_to_page(first)->get_numa_node();
  if (node_id >= g_router.get_active_nodes() || pfn_to_page(last)->get_numa_node() != node_id)
      [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  utils::NakedGuard guard{g_evacuation_lock};
  Evacuation evacuation{first, order, g_router.get_node(node_id), migrator};

  for (int round = 0; round < EVACUATION_ROUNDS; ++round) {
    // Drain the CPU caches first, or this CPU's share of the block would be the first place the
    // allocator offers to move a page to.
    (void)drain_cpu_caches(node_id);

    auto done = evacuation.round();
    if (!done) {
      return std::unexpected(done.error());
    }

    if (*done) {
      return {};
    }
  }

  return std::unexpected(Error::WouldBlock);
}

bool compact(std::uint32_t node_id, std::uint8_t order) noexcept {
  if (g_migrator.load(std::memory_order_acquire) == nullptr || order == 0 || order > MAX_ORDER ||
      node_id >= g_router.get_active_nodes()) [[unlikely]] {
    return false;
  }

  const MobilityZone& zone = g_router.get_node(node_id).get_zone(PageMobility::Movable);
  if (zone.has_free_block(order)) {
    return true;
  }

  constexpr std::size_t INLINE_CANDIDATES = 32;
  std::array<std::uint64_t, INLINE_CANDIDATES> inline_candidates{};
  klib::Vector<std::uint64_t> dyn_candidates{};
  std::span<std::uint64_t> candidates = inline_candidates;

  std::size_t bound = zone.compaction_candidate_bound(order);
  if (bound > INLINE_CANDIDATES && dyn_candidates.resize(bound)) {
    candidates = std::span{dyn_candidates.data(), dyn_candidates.size()};
  }

  std::size_t found = zone.compaction_candidates(order, candidates);
  if (found == 0) {
    return zone.has_free_block(order);
  }

  auto cand_end = candidates.begin() + static_cast<std::ptrdiff_t>(found);
  std::sort(candidates.begin(), cand_end);
  auto unique_end = std::unique(candidates.begin(), cand_end);
  std::size_t unique_count =
      static_cast<std::size_t>(std::distance(candidates.begin(), unique_end));

  // The fewest pages to move first. Blocks with something stuck in them are no use at all.
  using Ranked = std::pair<std::uint64_t, std::uint64_t>;
  std::array<Ranked, INLINE_CANDIDATES> inline_ranked{};
  klib::Vector<Ranked> dyn_ranked{};
  std::span<Ranked> ranked = inline_ranked;
  if (unique_count > INLINE_CANDIDATES && dyn_ranked.resize(unique_count)) {
    ranked = std::span{dyn_ranked.data(), dyn_ranked.size()};
  }

  std::size_t usable = 0;
  for (std::size_t i = 0; i < unique_count && usable < ranked.size(); ++i) {
    if (Census census = take_census(candidates[i], order); !census.stuck) {
      ranked[usable++] = {census.movable, candidates[i]};
    }
  }

  std::sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(usable));
  for (std::size_t i = 0; i < usable; ++i) {
    if (evacuate_block(PhysicalAddress{ranked[i].second * PAGE_SIZE}, order)) {
      return true;
    }
  }

  return zone.has_free_block(order);
}
}  // namespace kernel::memory::pmm
