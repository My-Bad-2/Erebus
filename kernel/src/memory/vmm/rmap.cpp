module;

#include <macros/assert.hpp>

module erebus.kernel;

import erebus.containers;
import erebus.libc;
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

namespace kernel::memory::vmm::rmap {
namespace {
using Guard = utils::PreemptGuard<utils::QSpinlock>;

// A reference to a frame or an object for as long as this lives.
class FrameRef {
  PhysicalAddress m_frame;
  std::uint8_t m_order;

 public:
  FrameRef(PhysicalAddress frame, std::uint8_t order) noexcept : m_frame(frame), m_order(order) {}
  ~FrameRef() noexcept { pmm::free_pages(m_frame, m_order); }

  FrameRef(const FrameRef&) = delete;
  FrameRef& operator=(const FrameRef&) = delete;
};

// Preemption off for as long as this lives.
class NoPreemption {
 public:
  NoPreemption() noexcept { hw::percpu::preempt_disable(); }
  ~NoPreemption() noexcept { hw::percpu::preempt_enable(); }

  NoPreemption(const NoPreemption&) = delete;
  NoPreemption& operator=(const NoPreemption&) = delete;
};

class ObjectRef {
  VMObject* m_object;

 public:
  explicit ObjectRef(VMObject* object) noexcept : m_object(object) {}
  ~ObjectRef() noexcept { m_object->drop_ref(); }

  ObjectRef(const ObjectRef&) = delete;
  ObjectRef& operator=(const ObjectRef&) = delete;
};

// A 2^order frame outside avoid. Frames of the block being emptied are kept until the end, so
// the allocator doesn't hand them out again straight away.
[[nodiscard]] std::optional<PhysicalAddress> allocate_outside(pmm::PageMobility mobility,
                                                              std::uint8_t order,
                                                              Avoid avoid) noexcept {
  constexpr std::size_t INLINE_REJECTED = 16;
  std::array<PhysicalAddress, INLINE_REJECTED> inline_rejected{};
  std::size_t inline_count = 0;
  klib::Vector<PhysicalAddress> extra_rejected{};

  std::optional<PhysicalAddress> found;
  while (true) {
    auto frame = pmm::alloc_pages(mobility, order);
    if (!frame) {
      break;
    }

    if (!avoid.overlaps(*frame, PAGE_SIZE << order)) {
      found = *frame;
      break;
    }

    if (inline_count < INLINE_REJECTED) {
      inline_rejected[inline_count++] = *frame;
    } else if (!extra_rejected.push_back(*frame)) [[unlikely]] {
      pmm::free_pages(*frame, order);
      break;
    }
  }

  for (std::size_t i = 0; i < inline_count; ++i) {
    pmm::free_pages(inline_rejected[i], order);
  }

  for (PhysicalAddress rejected : extra_rejected) {
    pmm::free_pages(rejected, order);
  }

  return found;
}
}  // namespace

// Has VMObject's insides to itself: the lists, the slots and the lock.
class Walker {
  using Slot = VMObject::Slot;

 public:
  // Calls visit(vma, address) for each VMA of owner and its shadows that maps page index, one lock
  // at a time (chains can outnumber a CPU's 4 MCS nodes). OutOfMemory: the walk is incomplete.
  template <typename Visit>
  [[nodiscard]] static std::expected<void, Error> for_each(VMObject* owner, std::size_t index,
                                                           Visit&& visit) noexcept {
    klib::Vector<VMObject*> pending;  // Each with a reference of the walk's.
    std::expected<void, Error> result{};
    VMObject* current = owner;  // The caller's reference keeps the first one.

    while (true) {
      VMObject* left_out = nullptr;  // One whose reference could not be kept in the list.
      {
        Guard guard{current->m_lock};
        for (VMArea* vma = current->m_mappings; vma != nullptr; vma = vma->next_mapping) {
          if (auto at = vma->address_of(index)) {
            utils::rcu::ReadGuard rcu;
            visit(*vma, *at);
          }
        }

        for (VMObject* child = current->m_children; child != nullptr;
             child = child->m_next_sibling) {
          if (child->lookup_local(index).state != Slot::State::Absent || !child->try_add_ref()) {
            continue;  // Hidden, or on its way out with nothing mapping it.
          }

          if (!pending.push_back(child)) [[unlikely]] {
            left_out = child;
            result = std::unexpected(Error::OutOfMemory);
            break;
          }
        }
      }

      // Outside the lock: dropping the last reference to a shadow takes its parent's.
      if (left_out != nullptr) {
        left_out->drop_ref();
      }

      if (current != owner) {
        current->drop_ref();
      }

      if (pending.empty()) {
        return result;
      }

      current = pending[pending.size() - 1];
      pending.pop_back();
    }
  }

  // A page of an object that moves with the others of a batch.
  struct Item {
    std::size_t index;
    PhysicalAddress frame;
  };

  // Unmaps and flushes every translation of items, once per VMA, with its object locked to keep it
  // alive. OutOfMemory: the walk is incomplete and translations may be left.
  [[nodiscard]] static std::expected<void, Error> unmap_batch(
      VMObject* owner, std::span<const Item> items) noexcept {
    KASSERT(items.size() <= 64);
    struct Pending {
      VMObject* object;       // With a reference of the walk's.
      std::uint64_t visible;  // The items no shadow on the way hides.
    };

    klib::Vector<Pending> pending;
    std::expected<void, Error> result{};
    Pending current{
        .object = owner,
        .visible = items.size() == 64 ? ~0ul : (std::uint64_t{1} << items.size()) - 1,
    };

    while (true) {
      VMObject* left_out = nullptr;
      {
        Guard guard{current.object->m_lock};
        for (const VMArea* vma = current.object->m_mappings; vma != nullptr;
             vma = vma->next_mapping) {
          PageSize size = vma->flags.get_page_size();
          PageMap& pagemap = vma->space->pagemap();
          std::uint64_t low = ~0ul;
          std::uint64_t high = 0;

          {
            utils::rcu::ReadGuard rcu;
            for (std::uint64_t left = current.visible; left != 0; left &= left - 1) {
              const Item& item = items[static_cast<std::size_t>(std::countr_zero(left))];
              auto at = vma->address_of(item.index);

              if (at && pagemap.clear_if(*at, item.frame, size)) {
                low = std::min(low, at->value());
                high = std::max(high, at->value() + vma->page_bytes());
              }
            }
          }

          if (high > low) {
            tlb::ShootdownCoordinator::broadcast(&pagemap, VirtualAddress{low}, high - low, size);
          }
        }

        for (VMObject* child = current.object->m_children; child != nullptr;
             child = child->m_next_sibling) {
          std::uint64_t visible = current.visible;
          for (std::uint64_t left = visible; left != 0; left &= left - 1) {
            auto i = static_cast<std::size_t>(std::countr_zero(left));
            if (child->lookup_local(items[i].index).state != Slot::State::Absent) {
              visible &= ~(std::uint64_t{1} << i);
            }
          }

          if (visible == 0 || !child->try_add_ref()) {
            continue;  // Hidden, or on its way out with nothing mapping it.
          }

          if (!pending.push_back(Pending{child, visible})) [[unlikely]] {
            left_out = child;
            result = std::unexpected(Error::OutOfMemory);
            break;
          }
        }
      }

      // Outside the lock: dropping the last reference to a shadow takes its parent's.
      if (left_out != nullptr) {
        left_out->drop_ref();
      }

      if (current.object != owner) {
        current.object->drop_ref();
      }

      if (pending.empty()) {
        return result;
      }

      current = pending[pending.size() - 1];
      pending.pop_back();
    }
  }

  [[nodiscard]] static std::expected<std::size_t, Error> count(VMObject* owner, std::size_t index,
                                                               PhysicalAddress frame) noexcept {
    std::size_t found = 0;
    auto walked = for_each(owner, index, [frame, &found](const VMArea& vma, VirtualAddress at) {
      if (auto mapped = vma.space->pagemap().translate(at);
          mapped && mapped->phys_address == frame) {
        ++found;
      }
    });

    return walked.transform([found] { return found; });
  }

  // A page on its way, and how it went.
  struct Move {
    PhysicalAddress frame;
    VMObject* owner;  // With a reference of the caller's, or null for a frame of nobody's.
    std::size_t index;
    PhysicalAddress destination;
    Error result;
    bool marked;  // Its slot holds the marker.
  };

  // Moves the pages of moves together, sharing the grace periods and
  // the shootdowns. Requires: each frame has a reference of the caller's, and moves.size() <= 64.
  static void migrate_batch(std::span<Move> moves, Avoid avoid) noexcept {
    // Somewhere to go first, while the allocator may still take its time.
    for (Move& move : moves) {
      if (move.owner == nullptr) {
        move.result = Error::NotFound;
      } else if (move.owner->mobility() != pmm::PageMobility::Movable) {
        move.result = Error::InvalidState;
      } else if (auto to =
                     allocate_outside(move.owner->mobility(), move.owner->page_order(), avoid)) {
        move.destination = *to;
        move.result = Error::Success;
      } else {
        move.result = Error::OutOfMemory;
      }
    }

    auto give_up = [](Move& move, Error error) {
      pmm::free_pages(move.destination, move.owner->page_order());
      move.destination = PhysicalAddress{};
      move.result = error;
    };

    // Waiters for a marked page may spin with preemption off; on this CPU they'd spin forever. So
    // nothing below may be preempted, the grace periods included.
    NoPreemption no_preemption;

    // Step 1. Two references are the object's and the caller's; anyone else's means a device or
    // someone else's scan holds the frame. Whoever pins one takes this lock to do it.
    bool any = false;
    for (Move& move : moves) {
      if (move.result != Error::Success) {
        continue;
      }

      Guard guard{move.owner->m_lock};
      Slot slot = move.owner->lookup_local(move.index);
      if (slot.state == Slot::State::Migrating) {
        give_up(move, Error::WouldBlock);
      } else if (slot.state != Slot::State::Present || slot.page != move.frame) {
        give_up(move, Error::NotFound);
      } else if (move.owner->pinned() || pmm::phys_to_page(move.frame)->get_ref() != 2) {
        give_up(move, Error::InvalidState);
      } else if (!move.owner->m_pages.replace(move.index, VMObject::pack(move.frame),
                                              VMObject::migrating())) {
        give_up(move, Error::NotFound);
      } else {
        move.marked = true;
        any = true;
      }
    }

    if (!any) {
      return;
    }

    // Step 2. Faults and copies that read a slot before its marker went in may still be making
    // translations of the frame. After this, they are done, and no new one can come.
    utils::rcu::synchronize();

    // Step 3, owner by owner. A walk that could not see every shadow may have left a translation,
    // so its pages stay where they are; nothing it did changes what they hold.
    for (std::size_t first = 0; first < moves.size(); ++first) {
      VMObject* owner = moves[first].owner;
      if (!moves[first].marked || (first != 0 && seen_before(moves, first))) {
        continue;
      }

      std::array<Item, 64> items{};
      std::size_t count = 0;
      for (std::size_t i = first; i < moves.size(); ++i) {
        if (moves[i].marked && moves[i].owner == owner) {
          items[count++] = Item{moves[i].index, moves[i].frame};
        }
      }

      if (auto unmapped = unmap_batch(owner, std::span{items}.first(count)); !unmapped)
          [[unlikely]] {
        for (std::size_t i = first; i < moves.size(); ++i) {
          if (moves[i].marked && moves[i].owner == owner) {
            Guard guard{owner->m_lock};
            (void)owner->m_pages.replace(moves[i].index, VMObject::migrating(),
                                         VMObject::pack(moves[i].frame));
            moves[i].marked = false;
            give_up(moves[i], unmapped.error());
          }
        }
      }
    }

    // Step 4. Copies that found a frame through a translation before step 3 took it away may
    // still be writing to it; after this, they are done.
    utils::rcu::synchronize();

    // Step 5. Nobody can reach the old frames anymore, or write to them.
    for (Move& move : moves) {
      if (!move.marked) {
        continue;
      }

      std::uint8_t order = move.owner->page_order();
      std::memcpy(DirectMap::phys_to_virt(move.destination).as<void>(),
                  DirectMap::phys_to_virt(move.frame).as<void>(), PAGE_SIZE << order);
      {
        Guard guard{move.owner->m_lock};
        pmm::phys_to_page(move.destination)->set_object(move.owner, move.index);
        [[maybe_unused]] bool replaced = move.owner->m_pages.replace(
            move.index, VMObject::migrating(), VMObject::pack(move.destination));
        KASSERT(replaced);
        pmm::phys_to_page(move.frame)->clear_object();
      }

      // The object's reference; the caller drops its own.
      pmm::free_pages(move.frame, order);
      move.marked = false;
    }
  }

  // Whether a move before at has the same owner, which walked for both already.
  [[nodiscard]] static bool seen_before(std::span<const Move> moves, std::size_t at) noexcept {
    for (std::size_t i = 0; i < at; ++i) {
      if (moves[i].owner == moves[at].owner && moves[i].marked) {
        return true;
      }
    }

    return false;
  }

  // Pins owner, if its page index is still in frame.
  [[nodiscard]] static std::expected<void, Error> pin(VMObject* owner, std::size_t index,
                                                      PhysicalAddress frame) noexcept {
    Guard guard{owner->m_lock};
    Slot slot = owner->lookup_local(index);
    if (slot.state == Slot::State::Migrating) {
      return std::unexpected(Error::WouldBlock);
    }

    if (slot.state != Slot::State::Present || slot.page != frame) {
      return std::unexpected(Error::NotFound);
    }

    owner->m_pinned.store(true, std::memory_order_release);
    return {};
  }

  static void insert_smallest(std::array<Item, 64>& items, std::size_t& count, std::size_t& max_pos,
                              const Item& candidate) noexcept {
    if (count < items.size()) {
      items[count] = candidate;
      if (count == 0 || candidate.index > items[max_pos].index) {
        max_pos = count;
      }

      ++count;
      return;
    }

    if (candidate.index >= items[max_pos].index) {
      return;
    }

    items[max_pos] = candidate;
    max_pos = 0;
    for (std::size_t i = 1; i < items.size(); ++i) {
      if (items[i].index > items[max_pos].index) {
        max_pos = i;
      }
    }
  }

  [[nodiscard]] static std::size_t collect_range_batch(VMObject* owner, std::size_t min_idx,
                                                       std::size_t end, std::array<Item, 64>& items,
                                                       std::size_t& max_pos,
                                                       bool& seen_migrating) noexcept {
    std::size_t count = 0;
    max_pos = 0;
    owner->m_pages.for_each([&](std::uint64_t key, const VMObject::PhysToken* token) noexcept {
      if (key < min_idx || key >= end) {
        return;
      }

      if (token == VMObject::migrating()) {
        seen_migrating = true;
        return;
      }

      insert_smallest(
          items, count, max_pos,
          Item{.index = static_cast<std::size_t>(key), .frame = VMObject::unpack(token)});
    });
    return count;
  }

  [[nodiscard]] static std::expected<void, Error> discard_batch(
      VMObject* owner, std::span<const Item> items) noexcept {
    NoPreemption no_preemption;
    std::array<bool, 64> can_free{};
    bool any_free = false;
    {
      Guard guard{owner->m_lock};
      if (owner->pinned()) {
        return std::unexpected(Error::InvalidState);
      }

      for (std::size_t i = 0; i < items.size(); ++i) {
        Slot slot = owner->lookup_local(items[i].index);
        if (slot.state != Slot::State::Present || slot.page != items[i].frame) {
          continue;
        }

        pmm::Page* page = pmm::phys_to_page(items[i].frame);
        if (page == nullptr || page->get_ref() != 1) {
          continue;
        }

        if (owner->m_pages.replace(items[i].index, VMObject::pack(items[i].frame),
                                   VMObject::migrating())) {
          can_free[i] = true;
          any_free = true;
        }
      }
    }

    if (any_free) {
      utils::rcu::synchronize();
    }

    if (auto unmapped = unmap_batch(owner, items); !unmapped) [[unlikely]] {
      if (any_free) {
        Guard guard{owner->m_lock};
        for (std::size_t i = 0; i < items.size(); ++i) {
          if (can_free[i]) {
            (void)owner->m_pages.replace(items[i].index, VMObject::migrating(),
                                         VMObject::pack(items[i].frame));
          }
        }
      }

      return unmapped;
    }

    if (!any_free) {
      return {};
    }

    utils::rcu::synchronize();
    std::uint8_t order = owner->page_order();
    std::array<PhysicalAddress, 64> to_free{};
    std::size_t free_count = 0;
    {
      Guard guard{owner->m_lock};
      for (std::size_t i = 0; i < items.size(); ++i) {
        if (!can_free[i]) {
          continue;
        }

        if (owner->m_pages.erase(items[i].index) != nullptr) {
          pmm::phys_to_page(items[i].frame)->clear_object();
          to_free[free_count++] = items[i].frame;
        }
      }
    }

    for (std::size_t i = 0; i < free_count; ++i) {
      pmm::free_pages(to_free[i], order);
    }

    return {};
  }

  [[nodiscard]] static std::expected<void, Error> unmap_range(VMObject* owner,
                                                              std::size_t first_page,
                                                              std::size_t pages,
                                                              bool discard_pages) noexcept {
    if (owner == nullptr) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    if (pages == 0) {
      return {};
    }

    if (first_page > ~std::size_t{0} - pages) [[unlikely]] {
      return std::unexpected(Error::OutOfBounds);
    }

    std::size_t end = first_page + pages;
    if (end > owner->m_max_pages.load(std::memory_order_acquire)) [[unlikely]] {
      return std::unexpected(Error::OutOfBounds);
    }

    if (discard_pages && owner->pinned()) {
      return std::unexpected(Error::InvalidState);
    }

    while (true) {
      std::size_t cursor = first_page;
      bool seen_migrating = false;

      while (cursor < end) {
        std::array<Item, 64> items{};
        std::size_t max_pos = 0;
        std::size_t count = 0;
        {
          Guard guard{owner->m_lock};
          count = collect_range_batch(owner, cursor, end, items, max_pos, seen_migrating);
        }

        if (count == 0) {
          break;
        }

        std::span<const Item> batch{items.data(), count};
        auto res = discard_pages ? discard_batch(owner, batch) : unmap_batch(owner, batch);
        if (!res) {
          return res;
        }

        std::size_t last = items[max_pos].index;
        if (last >= end - 1) {
          break;
        }

        cursor = last + 1;
      }

      if (!discard_pages || !seen_migrating) {
        return {};
      }

      if (owner->pinned()) {
        return std::unexpected(Error::InvalidState);
      }

      hw::pause();
    }
  }
};

namespace {
// The object frame holds a page of, and which page, with a reference to the object, if the
// caller's reference to the frame shows it still is one of them.
[[nodiscard]] std::optional<std::pair<VMObject*, std::size_t>> owner_of(
    const pmm::Page* page) noexcept {
  // The object's memory outlives its last reference by a grace period, so a pointer read here is
  // good enough to ask whether that reference is gone.
  utils::rcu::ReadGuard rcu;
  if (!page->is_object()) {
    return std::nullopt;
  }

  VMObject* owner = page->object.owner;
  std::size_t index = page->object.index;
  if (!owner->try_add_ref()) {
    return std::nullopt;
  }

  return std::pair{owner, index};
}

// Moves the pages in frames, each with a reference of the caller's, which is the frame's last
// once its page has moved; results says how each went.
void migrate_held(std::span<const PhysicalAddress> frames, std::span<Error> results,
                  Avoid avoid) noexcept {
  KASSERT(results.size() >= frames.size());
  for (std::size_t offset = 0; offset < frames.size(); offset += pmm::MIGRATION_BATCH) {
    std::size_t count = std::min(pmm::MIGRATION_BATCH, frames.size() - offset);
    std::array<Walker::Move, pmm::MIGRATION_BATCH> moves{};
    for (std::size_t i = 0; i < count; ++i) {
      auto owner = owner_of(pmm::phys_to_page(frames[offset + i]));
      moves[i] = Walker::Move{
          .frame = frames[offset + i],
          .owner = owner ? owner->first : nullptr,
          .index = owner ? owner->second : 0,
          .destination = PhysicalAddress{},
          .result = Error::Success,
          .marked = false,
      };
    }

    Walker::migrate_batch(std::span{moves}.first(count), avoid);
    for (std::size_t i = 0; i < count; ++i) {
      results[offset + i] = moves[i].result;
      if (moves[i].owner != nullptr) {
        moves[i].owner->drop_ref();
      }
    }
  }
}
}  // namespace

std::expected<PhysicalAddress, Error> migrate(PhysicalAddress frame, Avoid avoid) noexcept {
  if (!frame.is_aligned(PAGE_SIZE) || !pmm::pfn_valid(frame.value() / PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  // First a reference to the frame, so that it cannot be freed and handed to someone else while
  // its descriptor is read: one that is free has none to take.
  pmm::Page* page = pmm::phys_to_page(frame);
  if (!page->try_get_ref()) {
    return std::unexpected(Error::NotFound);
  }

  FrameRef frame_ref{frame, page->get_order()};
  auto owner = owner_of(page);
  if (!owner) {
    return std::unexpected(Error::NotFound);
  }

  ObjectRef object_ref{owner->first};
  std::array move{
      Walker::Move{
          .frame = frame,
          .owner = owner->first,
          .index = owner->second,
          .destination = PhysicalAddress{},
          .result = Error::Success,
          .marked = false,
      },
  };

  Walker::migrate_batch(move, avoid);
  if (move[0].result != Error::Success) {
    return std::unexpected(move[0].result);
  }

  return move[0].destination;
}

std::expected<void, Error> pin(PhysicalAddress frame) noexcept {
  if (!frame.is_aligned(PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!pmm::pfn_valid(frame.value() / PAGE_SIZE)) {
    return {};  // Not RAM the allocator hands out, a device's registers say: nothing moves it.
  }

  pmm::Page* page = pmm::phys_to_page(frame);
  if (!page->try_get_ref()) {
    return std::unexpected(Error::NotFound);
  }

  FrameRef frame_ref{frame, page->get_order()};
  auto owner = owner_of(page);
  if (!owner) {
    return {};  // Nothing moves a frame that is not a page of an object.
  }

  ObjectRef object_ref{owner->first};
  return Walker::pin(owner->first, owner->second, frame);
}

std::expected<std::size_t, Error> count_mappings(PhysicalAddress frame) noexcept {
  if (!frame.is_aligned(PAGE_SIZE) || !pmm::pfn_valid(frame.value() / PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  pmm::Page* page = pmm::phys_to_page(frame);
  if (!page->try_get_ref()) {
    return std::unexpected(Error::NotFound);
  }

  FrameRef frame_ref{frame, page->get_order()};
  auto owner = owner_of(page);
  if (!owner) {
    return std::unexpected(Error::NotFound);
  }

  ObjectRef object_ref{owner->first};
  return Walker::count(owner->first, owner->second, frame);
}

std::expected<void, Error> unmap_object_range(VMObject* owner, std::size_t first_page,
                                              std::size_t pages, bool discard_pages) noexcept {
  return Walker::unmap_range(owner, first_page, pages, discard_pages);
}

void initialize() noexcept {
  pmm::set_migrator([](std::span<const PhysicalAddress> frames, std::span<Error> results,
                       PhysicalAddress avoid_start, std::size_t avoid_bytes) noexcept {
    migrate_held(frames, results, Avoid{.start = avoid_start, .bytes = avoid_bytes});
  });
}
}  // namespace kernel::memory::vmm::rmap
