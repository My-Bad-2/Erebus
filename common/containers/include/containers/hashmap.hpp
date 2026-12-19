#pragma once

#include <cstring>

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

#include "containers/allocator.hpp"
#include "internal/compiler.h"
#include "containers/lock_policy.hpp"

namespace KLIB_NAMESPACE {
template <typename T>
concept HashMapKey = std::unsigned_integral<T> && sizeof(T) == 8;

namespace detail::swiss {
// Control bytes: a live slot holds the top 7 bits of its key's hash, the other two states have
// the top bit set so that one mask finds every free slot.
inline constexpr std::uint8_t CTRL_EMPTY = 0x80;
inline constexpr std::uint8_t CTRL_DELETED = 0xC0;
inline constexpr std::uint32_t GROUP_SIZE = 8;

inline constexpr std::uint64_t LSB = 0x0101010101010101ul;
inline constexpr std::uint64_t MSB = 0x8080808080808080ul;

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t hash(std::uint64_t key) noexcept {
  const __uint128_t product =
      static_cast<__uint128_t>(key ^ 0x9E3779B97F4A7C15ul) * 0xBF58476D1CE4E5B9ul;
  return static_cast<std::uint64_t>(product) ^ static_cast<std::uint64_t>(product >> 64);
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t match(std::uint64_t group,
                                                                std::uint8_t ctrl) noexcept {
  const std::uint64_t x = group ^ (LSB * ctrl);
  const std::uint64_t m = (x & 0x7F7F7F7F7F7F7F7Ful) + 0x7F7F7F7F7F7F7F7Ful;
  return ~(m | x | 0x7F7F7F7F7F7F7F7Ful);
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t match_free(std::uint64_t group) noexcept {
  return group & MSB;
}

[[nodiscard, gnu::always_inline]] inline std::uint64_t load_group(
    const std::uint8_t* ctrl) noexcept {
  std::uint64_t group;
  std::memcpy(&group, ctrl, sizeof(group));
  return group;
}
}  // namespace detail::swiss

template <HashMapKey K, typename V, std::size_t NumShards = 64, Allocator Alloc = GlobalAllocator,
          RwLockPolicy Lock = NoLock>
class FastHashMap {
  static_assert(std::has_single_bit(NumShards), "NumShards must be a power of 2");
  static constexpr std::uint32_t SHARD_BITS = std::countr_zero(NumShards);
  static_assert(SHARD_BITS <= 16, "too many shards");

  static constexpr std::uint32_t GROUP = detail::swiss::GROUP_SIZE;
  static constexpr std::uint32_t MIN_CAPACITY = 16;

  struct Entry {
    K key;
    V* value;
  };

  // Single allocation: header, then entries array, then one control byte per entry.
  struct Table {
    std::uint32_t capacity;
    std::uint32_t mask;
    Entry* entries;
    std::uint8_t* ctrl;
  };

  static_assert(alignof(Table) >= alignof(Entry) && sizeof(Table) % alignof(Entry) == 0,
                "Table header must preserve Entry alignment");

  struct alignas(std::hardware_destructive_interference_size) Shard {
    [[no_unique_address]] mutable Lock lock{};
    std::uint32_t size{0};
    std::uint32_t tombstones{0};
    Table* table{nullptr};
  };

  Shard m_shards[NumShards]{};
  [[no_unique_address]] Alloc m_alloc{};

  using ReadGuard = typename Lock::ReadGuard;
  using WriteGuard = typename Lock::WriteGuard;

  struct Hashed {
    std::uint64_t hash;
    std::uint8_t sig;
    Shard* shard;
  };

  template <typename Self>
  [[nodiscard]] auto locate_impl(this Self& self, K key) noexcept {
    const std::uint64_t hash = detail::swiss::hash(key);
    const auto shard = (hash >> (57 - SHARD_BITS)) & (NumShards - 1);
    using ShardPtr = std::conditional_t<std::is_const_v<Self>, const Shard*, Shard*>;
    struct Result {
      std::uint64_t hash;
      std::uint8_t sig;
      ShardPtr shard;
    };
    return Result{hash, static_cast<std::uint8_t>(hash >> 57), &self.m_shards[shard]};
  }

  [[nodiscard]] Hashed locate(K key) noexcept {
    const auto r = locate_impl(key);
    return {r.hash, r.sig, r.shard};
  }

  [[nodiscard]] static constexpr std::size_t table_bytes(std::uint32_t capacity) noexcept {
    return sizeof(Table) + (sizeof(Entry) + 1) * static_cast<std::size_t>(capacity);
  }

  [[nodiscard]] static std::uint32_t first_group(const Table* tbl, std::uint64_t hash) noexcept {
    return static_cast<std::uint32_t>(hash) & tbl->mask & ~(GROUP - 1);
  }

  [[nodiscard]] static std::uint32_t next_group(const Table* tbl, std::uint32_t idx) noexcept {
    return (idx + GROUP) & tbl->mask;
  }

  [[nodiscard]] Table* allocate_table(std::uint32_t capacity) noexcept {
    auto* tbl = static_cast<Table*>(m_alloc.allocate(table_bytes(capacity), alignof(Table)));
    if (!tbl) {
      return nullptr;
    }

    tbl->capacity = capacity;
    tbl->mask = capacity - 1;
    tbl->entries = reinterpret_cast<Entry*>(tbl + 1);
    tbl->ctrl = reinterpret_cast<std::uint8_t*>(tbl->entries + capacity);
    std::memset(tbl->ctrl, detail::swiss::CTRL_EMPTY, capacity);
    return tbl;
  }

  void deallocate_table(Table* tbl) noexcept {
    if (tbl != nullptr) {
      m_alloc.deallocate(tbl, table_bytes(tbl->capacity), alignof(Table));
    }
  }

  [[nodiscard]] static std::uint32_t find_slot(const Table* tbl, K key, const Hashed& h) noexcept {
    using namespace detail::swiss;

    for (std::uint32_t idx = first_group(tbl, h.hash);; idx = next_group(tbl, idx)) {
      const std::uint64_t group = load_group(&tbl->ctrl[idx]);

      for (std::uint64_t hits = match(group, h.sig); hits != 0; hits &= hits - 1) {
        const std::uint32_t slot = idx + (std::countr_zero(hits) >> 3);
        if (tbl->entries[slot].key == key) [[likely]] {
          return slot;
        }
      }

      // Inserts fill the first free slot on the probe path, so a key never lives past a group
      // that still has an empty slot.
      if (match(group, CTRL_EMPTY) != 0) {
        return tbl->capacity;
      }
    }
  }

  static void insert_unique(Table* tbl, K key, V* value, std::uint8_t sig,
                            std::uint64_t hash) noexcept {
    using namespace detail::swiss;

    for (std::uint32_t idx = first_group(tbl, hash);; idx = next_group(tbl, idx)) {
      const std::uint64_t free = match_free(load_group(&tbl->ctrl[idx]));
      if (free != 0) {
        const std::uint32_t slot = idx + (std::countr_zero(free) >> 3);
        tbl->entries[slot] = {key, value};
        tbl->ctrl[slot] = sig;
        return;
      }
    }
  }

  [[gnu::cold]] bool rehash(Shard& shard) noexcept {
    Table* old_tbl = shard.table;

    // Grow if genuinely filling up; if mostly tombstones, rebuild in place at the same size.
    const bool grow = shard.size * 2 >= old_tbl->capacity;
    if (grow && old_tbl->capacity > std::numeric_limits<std::uint32_t>::max() / 2) [[unlikely]] {
      return false;
    }

    Table* new_tbl = allocate_table(grow ? old_tbl->capacity * 2 : old_tbl->capacity);
    if (!new_tbl) [[unlikely]] {
      return false;
    }

    for (std::uint32_t i = 0; i < old_tbl->capacity; ++i) {
      if ((old_tbl->ctrl[i] & detail::swiss::CTRL_EMPTY) == 0) {
        const Entry& e = old_tbl->entries[i];
        insert_unique(new_tbl, e.key, e.value, old_tbl->ctrl[i], detail::swiss::hash(e.key));
      }
    }

    deallocate_table(old_tbl);
    shard.table = new_tbl;
    shard.tombstones = 0;
    return true;
  }

 public:
  constexpr FastHashMap() noexcept
    requires std::is_nothrow_default_constructible_v<Alloc>
  = default;

  constexpr explicit FastHashMap(Alloc alloc) noexcept
    requires std::is_nothrow_move_constructible_v<Alloc>
      : m_alloc(std::move(alloc)) {}

  FastHashMap(const FastHashMap&) = delete;
  FastHashMap& operator=(const FastHashMap&) = delete;

  ~FastHashMap() noexcept {
    for (Shard& shard : m_shards) {
      deallocate_table(shard.table);
    }
  }

  [[nodiscard]] V* lookup(K key) const noexcept {
    const auto h = locate_impl(key);
    ReadGuard guard(h.shard->lock);

    const Table* tbl = h.shard->table;
    if (!tbl) {
      return nullptr;
    }

    const Hashed hashed{h.hash, h.sig, nullptr};
    const std::uint32_t slot = find_slot(tbl, key, hashed);
    return slot != tbl->capacity ? tbl->entries[slot].value : nullptr;
  }

  bool insert(K key, V* value) noexcept {
    using namespace detail::swiss;

    const Hashed h = locate(key);
    Shard& shard = *h.shard;
    WriteGuard guard(shard.lock);

    if (!shard.table) [[unlikely]] {
      shard.table = allocate_table(MIN_CAPACITY);
      if (!shard.table) {
        return false;
      }
    }

    // Tombstones count toward the load so lookups always encounter an empty slot.
    if ((static_cast<std::uint64_t>(shard.size) + shard.tombstones) * 8 >=
        static_cast<std::uint64_t>(shard.table->capacity) * 7) {
      if (!rehash(shard) &&
          static_cast<std::uint64_t>(shard.size) + shard.tombstones + 1 >= shard.table->capacity) {
        return false;
      }
    }

    Table* tbl = shard.table;
    std::uint32_t target = tbl->capacity;

    for (std::uint32_t idx = first_group(tbl, h.hash);; idx = next_group(tbl, idx)) {
      const std::uint64_t group = load_group(&tbl->ctrl[idx]);

      for (std::uint64_t hits = match(group, h.sig); hits != 0; hits &= hits - 1) {
        if (tbl->entries[idx + (std::countr_zero(hits) >> 3)].key == key) {
          return false;
        }
      }

      if (target == tbl->capacity) {
        if (const std::uint64_t free = match_free(group); free != 0) {
          target = idx + (std::countr_zero(free) >> 3);
        }
      }

      if (match(group, CTRL_EMPTY) != 0) {
        break;
      }
    }

    if (tbl->ctrl[target] == CTRL_DELETED) {
      --shard.tombstones;
    }

    tbl->entries[target] = {key, value};
    tbl->ctrl[target] = h.sig;
    ++shard.size;
    return true;
  }

  bool replace(K key, V* expected, V* desired) noexcept {
    const Hashed h = locate(key);
    WriteGuard guard(h.shard->lock);

    Table* tbl = h.shard->table;
    if (!tbl) {
      return false;
    }

    const std::uint32_t slot = find_slot(tbl, key, h);
    if (slot == tbl->capacity || tbl->entries[slot].value != expected) {
      return false;
    }

    tbl->entries[slot].value = desired;
    return true;
  }

  [[nodiscard]] V* erase(K key) noexcept {
    using namespace detail::swiss;

    const Hashed h = locate(key);
    Shard& shard = *h.shard;
    WriteGuard guard(shard.lock);

    Table* tbl = shard.table;
    if (!tbl) {
      return nullptr;
    }

    const std::uint32_t slot = find_slot(tbl, key, h);
    if (slot == tbl->capacity) {
      return nullptr;
    }

    // A group with an empty slot never forced probes past it, so the slot can be marked empty.
    const std::uint32_t group_start = slot & ~(GROUP - 1);
    if (match(load_group(&tbl->ctrl[group_start]), CTRL_EMPTY) != 0) {
      tbl->ctrl[slot] = CTRL_EMPTY;
    } else {
      tbl->ctrl[slot] = CTRL_DELETED;
      ++shard.tombstones;
    }

    --shard.size;
    return tbl->entries[slot].value;
  }

  [[nodiscard]] std::size_t size() const noexcept {
    std::size_t total = 0;
    for (const Shard& shard : m_shards) {
      ReadGuard guard(shard.lock);
      total += shard.size;
    }

    return total;
  }

  template <typename Func>
  void for_each(Func&& callback) const noexcept {
    for (const Shard& shard : m_shards) {
      ReadGuard guard(shard.lock);

      const Table* tbl = shard.table;
      if (!tbl) {
        continue;
      }

      for (std::uint32_t i = 0; i < tbl->capacity; ++i) {
        if ((tbl->ctrl[i] & detail::swiss::CTRL_EMPTY) == 0) {
          callback(tbl->entries[i].key, tbl->entries[i].value);
        }
      }
    }
  }
};
}  // namespace KLIB_NAMESPACE