// Reverse mappings and what they are for: moving the page in a frame to another one while address
// spaces map it, and emptying blocks of physical memory that way. The faults are driven by hand,
// as in fork.cpp, since these page maps are never loaded into CR3; the pages are read and written
// with read_bytes() and write_bytes(), which go by the same rules as the kernel's copies to and
// from user memory, so a move never takes a write away from them.
#include "memory/vmm/rmap.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <span>

#include "core/errors.hpp"
#include "hal/hal.hpp"
#include "hal/smp/percpu.hpp"
#include "ktest.hpp"
#include "memory/heap.hpp"
#include "memory/memory.hpp"
#include "memory/pmm.hpp"
#include "memory/pmm/router.hpp"
#include "memory/vmm/vma/vm_object.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "utils/logger.hpp"
#include "utils/vector.hpp"

namespace kernel::testing {
namespace {
using memory::PAGE_SIZE;
using memory::PhysicalAddress;
using memory::VirtualAddress;
using memory::pmm::PageState;
using memory::vmm::AccessFlags;
using memory::vmm::AddressSpace;
using memory::vmm::PageSize;
using memory::vmm::VMObject;
namespace rmap = memory::vmm::rmap;

constexpr auto RW = AccessFlags::Read | AccessFlags::Write;
constexpr VirtualAddress USER_BASE{0x0000100000000000ul};
constexpr std::size_t PAGES = 8;
constexpr std::uint8_t HUGE_ORDER = 9;
constexpr std::size_t HUGE_BYTES = PAGE_SIZE << HUGE_ORDER;

[[nodiscard]] VirtualAddress page_of(const VirtualAddress base, const std::size_t i) noexcept {
  return base + static_cast<VirtualAddress::OffsetType>(i * PAGE_SIZE);
}

[[nodiscard]] std::uint64_t read_word(AddressSpace& space, const VirtualAddress at) noexcept {
  std::uint64_t word = 0;
  KEXPECT(space.read_bytes(at, std::as_writable_bytes(std::span{&word, 1})).has_value());
  return word;
}

void write_word(AddressSpace& space, const VirtualAddress at, const std::uint64_t word) noexcept {
  KEXPECT(space.write_bytes(at, std::as_bytes(std::span{&word, 1})).has_value());
}

// The frame that maps @p at right now, or the null address.
[[nodiscard]] PhysicalAddress frame_at(AddressSpace& space, const VirtualAddress at) noexcept {
  const auto found = space.pagemap().translate(at);
  return found ? found->phys_address : PhysicalAddress{};
}

[[nodiscard]] std::size_t mappings_of(const PhysicalAddress frame) noexcept {
  return rmap::count_mappings(frame).value_or(~std::size_t{0});
}

// Whether the 2^@p order frames at @p block are free in the zones, in one block or a larger one.
// A look without locks: fine while nothing else allocates.
[[nodiscard]] bool is_free_block(const PhysicalAddress block, const std::uint8_t order) noexcept {
  for (std::uint8_t o = order; o <= memory::pmm::MAX_ORDER; ++o) {
    const PhysicalAddress head = block.align_down(PAGE_SIZE << o);
    if (!memory::pmm::pfn_valid(head.value() / PAGE_SIZE)) {
      return false;
    }

    const memory::pmm::Flags flags{memory::pmm::phys_to_page(head)->flags.load()};
    if (flags.get_state() == PageState::Free && flags.get_order() >= o) {
      return true;
    }
  }

  return false;
}

// Whether any head in the 2^@p order frames at @p block is still taken by an evacuation.
[[nodiscard]] bool has_isolated_head(const PhysicalAddress block,
                                     const std::uint8_t order) noexcept {
  const std::uint64_t first = block.value() / PAGE_SIZE;
  for (std::uint64_t pfn = first; pfn < first + (std::uint64_t{1} << order); ++pfn) {
    const memory::pmm::Flags flags{memory::pmm::pfn_to_page(pfn)->flags.load()};
    if (flags.get_state() == PageState::Isolated) {
      return true;
    }
  }

  return false;
}

[[nodiscard]] bool inside(const PhysicalAddress frame, const PhysicalAddress block,
                          const std::size_t bytes) noexcept {
  return frame >= block && frame.value() < block.value() + bytes;
}

// Every free block smaller than 2 MiB in this node's movable zone, held until this goes. The
// allocator splits the smallest free block it has first, and those are the pieces left over
// between kernel allocations, all over low memory: with them out of the way, the next pages come
// out of a large block, split for them, with nothing else in it.
class Hoard {
  struct Held {
    PhysicalAddress block;
    std::uint8_t order;
  };

  utils::Vector<Held> m_held;

 public:
  Hoard() = default;
  Hoard(const Hoard&) = delete;
  Hoard& operator=(const Hoard&) = delete;

  ~Hoard() noexcept {
    for (std::size_t i = 0; i < m_held.size(); ++i) {
      memory::pmm::free_pages(m_held[i].block, m_held[i].order);
    }
  }

  // @return Whether the zone has no free block below 2 MiB left.
  [[nodiscard]] bool fill() noexcept {
    const memory::pmm::MobilityZone& zone =
        memory::pmm::g_router.get_node(hw::percpu::numa_node_id())
            .get_zone(memory::pmm::PageMobility::Movable);
    constexpr std::uint32_t SMALL = (1u << HUGE_ORDER) - 1;

    for (std::size_t taken = 0; taken < (std::size_t{1} << 20); ++taken) {
      const std::uint32_t small = zone.get_active_orders_bitmap() & SMALL;
      if (small == 0) {
        return true;
      }

      const auto order = static_cast<std::uint8_t>(std::countr_zero(small));
      const auto block = memory::pmm::alloc_pages(memory::pmm::PageMobility::Movable, order);
      if (!block || !m_held.push_back(Held{*block, order})) {
        if (block) {
          memory::pmm::free_pages(*block, order);
        }

        return false;
      }
    }

    return false;
  }
};
}  // namespace

// The page goes to another frame with what it holds; the translation goes with it, and comes back
// pointing at the new frame on the next touch. The pages around it stay where they are.
KTEST(Rmap, a_page_moves_with_what_it_holds) {
  auto* space = new AddressSpace(USER_BASE);
  const auto va = space->alloc(PAGES * PAGE_SIZE, RW);
  KREQUIRE(va.has_value());

  for (std::size_t i = 0; i < PAGES; ++i) {
    write_word(*space, page_of(*va, i), 0xA000 + i);
  }

  const PhysicalAddress neighbour = frame_at(*space, page_of(*va, 2));
  const PhysicalAddress before = frame_at(*space, page_of(*va, 1));
  KREQUIRE(!before.is_null());
  KEXPECT_EQ(mappings_of(before), 1u);

  const auto after = rmap::migrate(before);
  KREQUIRE(after.has_value());
  KEXPECT_NE(*after, before);
  KEXPECT(frame_at(*space, page_of(*va, 1)).is_null());

  KEXPECT_EQ(read_word(*space, page_of(*va, 1)), 0xA001u);
  KEXPECT_EQ(frame_at(*space, page_of(*va, 1)), *after);
  KEXPECT_EQ(mappings_of(*after), 1u);
  KEXPECT_EQ(frame_at(*space, page_of(*va, 2)), neighbour);

  for (std::size_t i = 0; i < PAGES; ++i) {
    KEXPECT_EQ(read_word(*space, page_of(*va, i)), 0xA000 + i);
  }

  delete space;
}

// One object in two address spaces: the move finds both translations through the object, and
// after it both spaces share the new frame as they shared the old one.
KTEST(Rmap, a_shared_page_moves_in_every_space) {
  VMObject* object = VMObject::create(memory::vmm::VMAType::SharedIPC, PageSize::Size4K, PAGES);
  KREQUIRE(object != nullptr);

  auto* first = new AddressSpace(USER_BASE);
  auto* second = new AddressSpace(USER_BASE);
  const auto in_first = first->map_object(object, PAGES * PAGE_SIZE, 0, RW);
  const auto in_second = second->map_object(object, PAGES * PAGE_SIZE, 0, RW);
  KREQUIRE(in_first.has_value());
  KREQUIRE(in_second.has_value());

  write_word(*first, page_of(*in_first, 3), 0x5EED);
  KEXPECT_EQ(read_word(*second, page_of(*in_second, 3)), 0x5EEDu);

  const PhysicalAddress before = frame_at(*first, page_of(*in_first, 3));
  KREQUIRE(!before.is_null());
  KEXPECT_EQ(frame_at(*second, page_of(*in_second, 3)), before);
  KEXPECT_EQ(mappings_of(before), 2u);

  const auto after = rmap::migrate(before);
  KREQUIRE(after.has_value());
  KEXPECT(frame_at(*first, page_of(*in_first, 3)).is_null());
  KEXPECT(frame_at(*second, page_of(*in_second, 3)).is_null());

  write_word(*second, page_of(*in_second, 3), 0xFEED);
  KEXPECT_EQ(read_word(*first, page_of(*in_first, 3)), 0xFEEDu);
  KEXPECT_EQ(frame_at(*first, page_of(*in_first, 3)), *after);
  KEXPECT_EQ(frame_at(*second, page_of(*in_second, 3)), *after);
  KEXPECT_EQ(mappings_of(*after), 2u);

  delete first;
  delete second;
  object->drop_ref();
}

// After a fork, parent and child read the same frame through shadows of their own. Moving it keeps
// them sharing it until one of them writes, and then that one gets a copy and the other does not
// see it. A shadow with a copy of its own hides the original from its VMAs: they are not counted.
KTEST(Rmap, a_forked_page_moves_and_stays_copy_on_write) {
  auto* parent = new AddressSpace(USER_BASE);
  const auto va = parent->alloc(PAGES * PAGE_SIZE, RW);
  KREQUIRE(va.has_value());
  write_word(*parent, *va, 111);

  auto* child = new AddressSpace(USER_BASE);
  KREQUIRE(parent->clone_into(*child).has_value());
  KEXPECT_EQ(read_word(*child, *va), 111u);

  const PhysicalAddress shared = frame_at(*parent, *va);
  KREQUIRE(!shared.is_null());
  KEXPECT_EQ(frame_at(*child, *va), shared);
  KEXPECT_EQ(mappings_of(shared), 2u);

  const auto moved = rmap::migrate(shared);
  KREQUIRE(moved.has_value());
  KEXPECT_EQ(read_word(*child, *va), 111u);
  KEXPECT_EQ(read_word(*parent, *va), 111u);
  KEXPECT_EQ(frame_at(*child, *va), *moved);
  KEXPECT_EQ(mappings_of(*moved), 2u);

  write_word(*parent, *va, 222);
  KEXPECT_EQ(read_word(*parent, *va), 222u);
  KEXPECT_EQ(read_word(*child, *va), 111u);
  KEXPECT_NE(frame_at(*parent, *va), *moved);
  KEXPECT_EQ(mappings_of(*moved), 1u);

  // With both copies made, nothing maps the original any more, and it still moves.
  write_word(*child, *va, 333);
  KEXPECT_EQ(mappings_of(*moved), 0u);
  KEXPECT(rmap::migrate(*moved).has_value());
  KEXPECT_EQ(read_word(*parent, *va), 222u);
  KEXPECT_EQ(read_word(*child, *va), 333u);

  delete child;
  delete parent;
}

// What has to stay put does: kernel memory, a frame someone else holds a reference to (a device,
// say), the pages of a pinned object, and those an alias reaches without their object knowing.
KTEST(Rmap, pinned_frames_stay_where_they_are) {
  const auto kernel_page =
      memory::vmm::kernel_space()->alloc(PAGE_SIZE, RW | AccessFlags::Populate);
  KREQUIRE(kernel_page.has_value());
  const PhysicalAddress kernel_frame = frame_at(*memory::vmm::kernel_space(), *kernel_page);
  KEXPECT_EQ(rmap::migrate(kernel_frame).error_or(Error::Success), Error::InvalidState);
  KEXPECT(memory::vmm::kernel_space()->free(*kernel_page).has_value());

  auto* space = new AddressSpace(USER_BASE);
  const auto va = space->alloc(PAGES * PAGE_SIZE, RW);
  KREQUIRE(va.has_value());
  for (std::size_t i = 0; i < PAGES; ++i) {
    write_word(*space, page_of(*va, i), 0xB000 + i);
  }

  const PhysicalAddress held = frame_at(*space, page_of(*va, 0));
  KREQUIRE(memory::pmm::phys_to_page(held)->try_get_ref());
  KEXPECT_EQ(rmap::migrate(held).error_or(Error::Success), Error::InvalidState);
  memory::pmm::free_pages(held);
  KEXPECT(rmap::migrate(held).has_value());

  const PhysicalAddress aliased = frame_at(*space, page_of(*va, 1));
  const auto alias = space->create_alias(page_of(*va, 1), PAGE_SIZE, AccessFlags::Read);
  KREQUIRE(alias.has_value());
  KEXPECT_EQ(rmap::migrate(aliased).error_or(Error::Success), Error::InvalidState);
  KEXPECT_EQ(read_word(*space, *alias), 0xB001u);
  KEXPECT(space->destroy_alias(*alias).has_value());

  delete space;

  VMObject* object = VMObject::create(memory::vmm::VMAType::SharedIPC, PageSize::Size4K, 1);
  KREQUIRE(object != nullptr);
  const auto page = object->get_page(0);
  KREQUIRE(page.has_value());
  KEXPECT(rmap::migrate(*page).has_value());  // Movable until pinned.
  object->pin();
  const auto pinned = object->get_page(0);
  KREQUIRE(pinned.has_value());
  KEXPECT_EQ(rmap::migrate(*pinned).error_or(Error::Success), Error::InvalidState);
  object->drop_ref();
}

// A frame that holds no page of an object is nothing to move, and neither is a free one.
KTEST(Rmap, only_pages_of_objects_move) {
  const auto loose = memory::pmm::alloc_pages(memory::pmm::PageMobility::Movable, 0);
  KREQUIRE(loose.has_value());
  KEXPECT_EQ(rmap::migrate(*loose).error_or(Error::Success), Error::NotFound);
  KEXPECT_EQ(rmap::count_mappings(*loose).error_or(Error::Success), Error::NotFound);
  memory::pmm::free_pages(*loose);
  KEXPECT_EQ(rmap::migrate(*loose + 1).error_or(Error::Success), Error::InvalidArgument);
}

// A 2 MiB page moves as one, to a 2 MiB frame of its own.
KTEST(Rmap, a_huge_page_moves_whole) {
  auto* space = new AddressSpace(USER_BASE);
  const auto va = space->alloc(HUGE_BYTES, RW, memory::vmm::CacheMode::WriteBack, PageSize::Size2M);
  KREQUIRE(va.has_value());

  const VirtualAddress last = *va + static_cast<VirtualAddress::OffsetType>(HUGE_BYTES - 8);
  if (!space->write_bytes(*va, std::as_bytes(std::span{&HUGE_BYTES, 1}))) {
    delete space;
    KTEST_SKIP("no free 2 MiB block for the page");
  }

  write_word(*space, last, 0xE11D);
  const PhysicalAddress before = frame_at(*space, *va);
  KREQUIRE(before.is_aligned(HUGE_BYTES));

  const auto after = rmap::migrate(before);
  if (!after && after.error() == Error::OutOfMemory) {
    delete space;
    KTEST_SKIP("no second free 2 MiB block to move the page to");
  }

  KREQUIRE(after.has_value());
  KEXPECT(after->is_aligned(HUGE_BYTES));
  KEXPECT_EQ(read_word(*space, *va), HUGE_BYTES);
  KEXPECT_EQ(read_word(*space, last), 0xE11Du);
  KEXPECT_EQ(frame_at(*space, last), *after + (HUGE_BYTES - 8));

  delete space;
}

// Every CPU adds one to each word of a page of its own, a whole page at a time, through the
// kernel's copies, while CPU 0 does nothing but move those pages. A copy that went to the old frame
// after the move had copied it, or part of it, would lose its tail, and leave words behind; so
// would one through a translation of the old frame that a fault made while the move was on.
KTEST_ALL_CPUS(Rmap, moves_lose_no_writes, cpu) {
  constexpr std::size_t WORDS = PAGE_SIZE / sizeof(std::uint64_t);
  constexpr std::uint64_t ADDS = 2000;
  static AddressSpace* space = nullptr;
  static VMObject* object = nullptr;
  static VirtualAddress base{};
  static std::atomic<std::uint32_t> finished{0};
  static std::atomic<std::uint64_t> moves{0};

  const std::uint32_t cpus = cpu_count();
  const std::uint32_t writers = cpus > 1 ? cpus - 1 : 1;
  const bool mover = cpu == 0 && cpus > 1;
  if (cpu == 0) {
    space = new AddressSpace(USER_BASE);
    object = VMObject::create(memory::vmm::VMAType::SharedIPC, PageSize::Size4K, cpus);
    KEXPECT(object != nullptr);
    const auto va = object != nullptr ? space->map_object(object, cpus * PAGE_SIZE, 0, RW)
                                      : std::unexpected(Error::OutOfMemory);
    KEXPECT(va.has_value());
    base = va.value_or(VirtualAddress{});
    finished.store(0);
    moves.store(0);
  }

  sync_cpus();

  // The frame comes from the object, not from a translation: the next move of a page need not
  // wait for its writer to fault it back in, and often meets that fault halfway.
  const auto move = [](const std::size_t page) {
    if (const auto frame = object->get_page(page); frame && rmap::migrate(*frame)) {
      moves.fetch_add(1, std::memory_order_relaxed);
    }
  };

  if (!base.is_null() && !mover) {
    auto* words =
        static_cast<std::uint64_t*>(memory::heap::kmalloc(PAGE_SIZE, alignof(std::uint64_t)));
    KEXPECT(words != nullptr);
    const VirtualAddress mine = page_of(base, cpu);
    for (std::uint64_t n = 0; words != nullptr && n < ADDS; ++n) {
      const std::span<std::byte> bytes{reinterpret_cast<std::byte*>(words), PAGE_SIZE};
      KEXPECT(space->read_bytes(mine, bytes).has_value());
      for (std::size_t w = 0; w < WORDS; ++w) {
        ++words[w];
      }

      KEXPECT(space->write_bytes(mine, bytes).has_value());
      if (cpus == 1 && n % 4 == 0) {
        move(cpu);
      }
    }

    memory::heap::kfree(words);
    finished.fetch_add(1, std::memory_order_acq_rel);
  }

  // A few times in a row each: a writer that comes back for its page after one move then often
  // faults it in while the next move gets going.
  for (std::size_t n = 0;
       mover && !base.is_null() && finished.load(std::memory_order_acquire) < writers; ++n) {
    move(1 + n / 8 % writers);
  }

  sync_cpus();

  if (cpu == 0) {
    // What counts is what the object holds: a translation of the old frame left behind would
    // have taken every write since, and show them, while the page itself went without.
    std::size_t short_words = 0;
    for (std::uint32_t c = cpus > 1 ? 1 : 0; c < cpus && !base.is_null(); ++c) {
      KEXPECT(space->evict_page(page_of(base, c)).has_value());
      for (std::size_t w = 0; w < WORDS; ++w) {
        const VirtualAddress at =
            page_of(base, c) + static_cast<VirtualAddress::OffsetType>(w * sizeof(std::uint64_t));
        short_words += read_word(*space, at) != ADDS ? 1 : 0;
      }
    }

    KEXPECT_EQ(short_words, 0u);
    KEXPECT_GT(moves.load(), 0u);
    utils::logger::info("Rmap: {} moves under {} CPUs writing\n", moves.load(), writers);
    delete space;
    if (object != nullptr) {
      object->drop_ref();
    }
  }
}

// A 2 MiB block with user pages in it gives every one of them up; they carry on elsewhere with
// what they hold, and the block goes back to the zone in one piece. The pages come out of a large
// block (see Hoard), and the blocks are tried from the last pages back, in case a CPU's cache
// still had a few small pieces to hand out first.
KTEST(Compaction, a_block_of_user_pages_empties) {
  constexpr std::size_t MANY = 1024;
  constexpr std::size_t MAX_TRIES = 8;

  Hoard hoard;
  if (!hoard.fill()) {
    KTEST_SKIP("could not take every small free block out of the way");
  }

  auto* space = new AddressSpace(USER_BASE);
  const auto va = space->alloc(MANY * PAGE_SIZE, RW);
  KREQUIRE(va.has_value());
  for (std::size_t i = 0; i < MANY; ++i) {
    write_word(*space, page_of(*va, i), 0xC000 + i);
  }

  std::array<PhysicalAddress, MAX_TRIES> tried{};
  std::size_t tries = 0;
  PhysicalAddress block{};
  for (std::size_t i = MANY; i-- > 0 && tries < MAX_TRIES && block.is_null();) {
    const PhysicalAddress candidate = frame_at(*space, page_of(*va, i)).align_down(HUGE_BYTES);
    if (std::find(tried.begin(), tried.begin() + tries, candidate) != tried.begin() + tries) {
      continue;
    }

    tried[tries++] = candidate;
    const auto evacuated = memory::pmm::evacuate_block(candidate, HUGE_ORDER);
    if (!evacuated && evacuated.error() == Error::InvalidState) {
      KEXPECT(!has_isolated_head(candidate, HUGE_ORDER));
      continue;
    }

    KREQUIRE_EQ(evacuated.error_or(Error::Success), Error::Success);
    block = candidate;
  }

  if (block.is_null()) {
    delete space;
    KTEST_SKIP("every block the pages are in holds memory that cannot move");
  }

  KEXPECT(is_free_block(block, HUGE_ORDER));
  KEXPECT(!has_isolated_head(block, HUGE_ORDER));

  std::size_t moved = 0;
  for (std::size_t i = 0; i < MANY; ++i) {
    // A page that moved has no translation until it is touched again.
    moved += frame_at(*space, page_of(*va, i)).is_null() ? 1 : 0;
    KEXPECT_EQ(read_word(*space, page_of(*va, i)), 0xC000 + i);
    KEXPECT(!inside(frame_at(*space, page_of(*va, i)), block, HUGE_BYTES));
  }

  KEXPECT_GT(moved, 0u);
  utils::logger::info("Compaction: {} pages moved out of {} after {} tries\n", moved, block, tries);
  delete space;
}

// A block that is one huge page moves as a whole, and comes back free.
KTEST(Compaction, a_block_that_is_one_huge_page_empties) {
  auto* space = new AddressSpace(USER_BASE);
  const auto va = space->alloc(HUGE_BYTES, RW, memory::vmm::CacheMode::WriteBack, PageSize::Size2M);
  KREQUIRE(va.has_value());

  const VirtualAddress last = *va + static_cast<VirtualAddress::OffsetType>(HUGE_BYTES - 8);
  const std::uint64_t first_word = 0xF1257;
  if (!space->write_bytes(*va, std::as_bytes(std::span{&first_word, 1}))) {
    delete space;
    KTEST_SKIP("no free 2 MiB block for the page");
  }

  write_word(*space, last, 0x1A57);
  const PhysicalAddress block = frame_at(*space, *va);
  const auto evacuated = memory::pmm::evacuate_block(block, HUGE_ORDER);
  if (!evacuated && evacuated.error() == Error::OutOfMemory) {
    delete space;
    KTEST_SKIP("no second free 2 MiB block to move the page to");
  }

  KREQUIRE(evacuated.has_value());
  KEXPECT(is_free_block(block, HUGE_ORDER));
  KEXPECT_EQ(read_word(*space, *va), first_word);
  KEXPECT_EQ(read_word(*space, last), 0x1A57u);
  KEXPECT_NE(frame_at(*space, *va), block);
  delete space;
}

// Something that cannot move ends the evacuation, which then gives back what it had taken: no
// part of the block is left out of circulation.
KTEST(Compaction, an_unmovable_page_keeps_its_block_and_nothing_is_lost) {
  const auto loose = memory::pmm::alloc_pages(memory::pmm::PageMobility::Movable, 0);
  KREQUIRE(loose.has_value());

  const PhysicalAddress block = loose->align_down(HUGE_BYTES);
  KEXPECT_EQ(memory::pmm::evacuate_block(block, HUGE_ORDER).error_or(Error::Success),
             Error::InvalidState);
  KEXPECT(!has_isolated_head(block, HUGE_ORDER));
  memory::pmm::free_pages(*loose);

  KEXPECT_EQ(
      memory::pmm::evacuate_block(PhysicalAddress{PAGE_SIZE}, HUGE_ORDER).error_or(Error::Success),
      Error::InvalidAlignment);
}

// With a free block of the size asked for, compaction has nothing to do and says so.
KTEST(Compaction, a_free_block_is_enough) {
  const auto block = memory::pmm::alloc_pages(memory::pmm::PageMobility::Movable, HUGE_ORDER);
  if (!block) {
    KTEST_SKIP("no free 2 MiB block to begin with");
  }

  memory::pmm::free_pages(*block, HUGE_ORDER);
  KEXPECT(memory::pmm::compact(hw::percpu::numa_node_id(), HUGE_ORDER));
  KEXPECT(!memory::pmm::compact(hw::percpu::numa_node_id(), 0));
}
}  // namespace kernel::testing
