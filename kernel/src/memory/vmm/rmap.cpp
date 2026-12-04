#include "memory/vmm/rmap.hpp"

#include <string.h>

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <span>
#include <utility>

#include "hal/smp/percpu.hpp"
#include "memory/pmm.hpp"
#include "memory/vmm/pagemap/tlb.hpp"
#include "memory/vmm/vma/vm_object.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "utils/rcu/rcu.hpp"
#include "utils/vector.hpp"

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
  constexpr std::size_t MAX_REJECTED = 16;
  std::array<PhysicalAddress, MAX_REJECTED> rejected{};
  std::size_t rejected_count = 0;

  std::optional<PhysicalAddress> found;
  while (rejected_count < MAX_REJECTED) {
    const auto frame = pmm::alloc_pages(mobility, order);
    if (!frame) {
      break;
    }

    if (!avoid.overlaps(*frame, PAGE_SIZE << order)) {
      found = *frame;
      break;
    }

    rejected[rejected_count++] = *frame;
  }

  for (std::size_t i = 0; i < rejected_count; ++i) {
    pmm::free_pages(rejected[i], order);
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
    utils::Vector<VMObject*> pending;  // Each with a reference of the walk's.
    std::expected<void, Error> result{};
    VMObject* current = owner;  // The caller's reference keeps the first one.

    while (true) {
      VMObject* left_out = nullptr;  // One whose reference could not be kept in the list.
      {
        const Guard guard{current->m_lock};
        for (VMArea* vma = current->m_mappings; vma != nullptr; vma = vma->next_mapping) {
          if (const auto at = vma->address_of(index)) {
            const utils::rcu::ReadGuard rcu;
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

    utils::Vector<Pending> pending;
    std::expected<void, Error> result{};
    Pending current{
        .object = owner,
        .visible = items.size() == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << items.size()) - 1,
    };

    while (true) {
      VMObject* left_out = nullptr;
      {
        const Guard guard{current.object->m_lock};
        for (const VMArea* vma = current.object->m_mappings; vma != nullptr;
             vma = vma->next_mapping) {
          const PageSize size = vma->flags.get_page_size();
          PageMap& pagemap = vma->space->pagemap();
          std::uint64_t low = ~std::uint64_t{0};
          std::uint64_t high = 0;

          {
            const utils::rcu::ReadGuard rcu;
            for (std::uint64_t left = current.visible; left != 0; left &= left - 1) {
              const Item& item = items[static_cast<std::size_t>(std::countr_zero(left))];
              const auto at = vma->address_of(item.index);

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
            const auto i = static_cast<std::size_t>(std::countr_zero(left));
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
    const auto walked =
        for_each(owner, index, [frame, &found](const VMArea& vma, const VirtualAddress at) {
          if (const auto mapped = vma.space->pagemap().translate(at);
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

  // Moves the pages of moves together, each as rmap.hpp says, sharing the grace periods and
  // the shootdowns. Requires: each frame has a reference of the caller's, and moves.size() <= 64.
  static void migrate_batch(std::span<Move> moves, Avoid avoid) noexcept {
    // Somewhere to go first, while the allocator may still take its time.
    for (Move& move : moves) {
      if (move.owner == nullptr) {
        move.result = Error::NotFound;
      } else if (move.owner->mobility() != pmm::PageMobility::Movable) {
        move.result = Error::InvalidState;
      } else if (const auto to =
                     allocate_outside(move.owner->mobility(), move.owner->page_order(), avoid)) {
        move.destination = *to;
        move.result = Error::Success;
      } else {
        move.result = Error::OutOfMemory;
      }
    }

    const auto give_up = [](Move& move, Error error) {
      pmm::free_pages(move.destination, move.owner->page_order());
      move.destination = PhysicalAddress{};
      move.result = error;
    };

    // Waiters for a marked page may spin with preemption off; on this CPU they'd spin forever. So
    // nothing below may be preempted, the grace periods included.
    const NoPreemption no_preemption;

    // Step 1. Two references are the object's and the caller's; anyone else's means a device or
    // someone else's scan holds the frame. Whoever pins one takes this lock to do it.
    bool any = false;
    for (Move& move : moves) {
      if (move.result != Error::Success) {
        continue;
      }

      const Guard guard{move.owner->m_lock};
      const Slot slot = move.owner->lookup_local(move.index);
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

      if (const auto unmapped = unmap_batch(owner, std::span{items}.first(count)); !unmapped)
          [[unlikely]] {
        for (std::size_t i = first; i < moves.size(); ++i) {
          if (moves[i].marked && moves[i].owner == owner) {
            const Guard guard{owner->m_lock};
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

      const std::uint8_t order = move.owner->page_order();
      klib::memcpy(DirectMap::phys_to_virt(move.destination).as<void>(),
                   DirectMap::phys_to_virt(move.frame).as<void>(), PAGE_SIZE << order);
      {
        const Guard guard{move.owner->m_lock};
        pmm::phys_to_page(move.destination)->set_object(move.owner, move.index);
        [[maybe_unused]] const bool replaced = move.owner->m_pages.replace(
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
    const Guard guard{owner->m_lock};
    const Slot slot = owner->lookup_local(index);
    if (slot.state == Slot::State::Migrating) {
      return std::unexpected(Error::WouldBlock);
    }

    if (slot.state != Slot::State::Present || slot.page != frame) {
      return std::unexpected(Error::NotFound);
    }

    owner->m_pinned.store(true, std::memory_order_release);
    return {};
  }
};

namespace {
// The object frame holds a page of, and which page, with a reference to the object, if the
// caller's reference to the frame shows it still is one of them.
[[nodiscard]] std::optional<std::pair<VMObject*, std::size_t>> owner_of(
    const pmm::Page* page) noexcept {
  // The object's memory outlives its last reference by a grace period, so a pointer read here is
  // good enough to ask whether that reference is gone.
  const utils::rcu::ReadGuard rcu;
  if (!page->is_object()) {
    return std::nullopt;
  }

  VMObject* owner = page->object.owner;
  const std::size_t index = page->object.index;
  if (!owner->try_add_ref()) {
    return std::nullopt;
  }

  return std::pair{owner, index};
}

// Moves the pages in frames, each with a reference of the caller's, which is the frame's last
// once its page has moved; results says how each went.
void migrate_held(std::span<const PhysicalAddress> frames, std::span<Error> results,
                  Avoid avoid) noexcept {
  KASSERT(frames.size() <= pmm::MIGRATION_BATCH && results.size() >= frames.size());
  std::array<Walker::Move, pmm::MIGRATION_BATCH> moves{};
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const auto owner = owner_of(pmm::phys_to_page(frames[i]));
    moves[i] = Walker::Move{
        .frame = frames[i],
        .owner = owner ? owner->first : nullptr,
        .index = owner ? owner->second : 0,
        .destination = PhysicalAddress{},
        .result = Error::Success,
        .marked = false,
    };
  }

  Walker::migrate_batch(std::span{moves}.first(frames.size()), avoid);
  for (std::size_t i = 0; i < frames.size(); ++i) {
    results[i] = moves[i].result;
    if (moves[i].owner != nullptr) {
      moves[i].owner->drop_ref();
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

  const FrameRef frame_ref{frame, page->get_order()};
  const auto owner = owner_of(page);
  if (!owner) {
    return std::unexpected(Error::NotFound);
  }

  const ObjectRef object_ref{owner->first};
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

  const FrameRef frame_ref{frame, page->get_order()};
  const auto owner = owner_of(page);
  if (!owner) {
    return {};  // Nothing moves a frame that is not a page of an object.
  }

  const ObjectRef object_ref{owner->first};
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

  const FrameRef frame_ref{frame, page->get_order()};
  const auto owner = owner_of(page);
  if (!owner) {
    return std::unexpected(Error::NotFound);
  }

  const ObjectRef object_ref{owner->first};
  return Walker::count(owner->first, owner->second, frame);
}

void initialize() noexcept {
  pmm::set_migrator([](std::span<const PhysicalAddress> frames, std::span<Error> results,
                       PhysicalAddress avoid_start, std::size_t avoid_bytes) noexcept {
    migrate_held(frames, results, Avoid{.start = avoid_start, .bytes = avoid_bytes});
  });
}
}  // namespace kernel::memory::vmm::rmap
