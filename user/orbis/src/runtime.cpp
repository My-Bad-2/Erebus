module erebus.svc.orbis;

import erebus.base;
import erebus.crypto;
import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.sys;
import std;

namespace user::orbis_srv {
namespace {
[[nodiscard]] bool has_hw_rdrand() noexcept {
  std::uint32_t eax = 1;
  std::uint32_t ebx = 0;
  std::uint32_t ecx = 0;
  std::uint32_t edx = 0;
  asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
  return (ecx & (1u << 30)) != 0;
}

// Keep out of line so Clang cannot hoist `rdrand` above the CPUID check on x86-64-v2 CPUs.
[[gnu::noinline, nodiscard]] bool try_rdrand64(std::uint64_t& out) noexcept {
  for (int attempt = 0; attempt < 8; ++attempt) {
    unsigned char ok = 0;
    std::uint64_t val = 0;
    asm volatile("rdrand %0; setc %1" : "=r"(val), "=qm"(ok));
    if (ok != 0) {
      out = val;
      return true;
    }
  }

  return false;
}

[[nodiscard]] std::uint64_t read_tsc() noexcept {
  std::uint32_t lo = 0;
  std::uint32_t hi = 0;
  asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

[[nodiscard]] bool is_all_zero(std::span<const std::byte> data) noexcept {
  for (std::byte b : data) {
    if (b != std::byte{0}) {
      return false;
    }
  }

  return true;
}
}  // namespace

void PageCache::evict_pool_for(std::size_t needed) noexcept {
  while (m_pool_head != nullptr) {
    if (m_allocated_bytes <= m_max_bytes && m_pooled_bytes <= m_max_bytes - m_allocated_bytes &&
        needed <= (m_max_bytes - m_allocated_bytes) - m_pooled_bytes) {
      return;
    }

    PooledPage* node = m_pool_head;
    m_pool_head = node->next;
    --m_pool_count;
    m_pooled_bytes = (m_pooled_bytes >= sys::PAGE_SIZE) ? (m_pooled_bytes - sys::PAGE_SIZE) : 0;
    (void)sys::mem::unmap(node);
  }
}

void PageCache::purge_pool() noexcept {
  while (m_pool_head != nullptr) {
    PooledPage* node = m_pool_head;
    m_pool_head = node->next;
    (void)sys::mem::unmap(node);
  }

  m_pool_count = 0;
  m_pooled_bytes = 0;
}

void PageCache::purge_pool_secure() noexcept {
  while (m_pool_head != nullptr) {
    PooledPage* node = m_pool_head;
    m_pool_head = node->next;
    ulib::crypto::secure_zero(
        std::span<std::byte>{reinterpret_cast<std::byte*>(node), sys::PAGE_SIZE});
    (void)sys::mem::unmap(node);
  }

  m_pool_count = 0;
  m_pooled_bytes = 0;
}

std::byte* PageCache::alloc_aligned(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return nullptr;
  }

  if (bytes == sys::PAGE_SIZE) {
    if (m_pool_head != nullptr) {
      PooledPage* node = m_pool_head;
      m_pool_head = node->next;
      node->next = nullptr;
      --m_pool_count;
      m_pooled_bytes = (m_pooled_bytes >= sys::PAGE_SIZE) ? (m_pooled_bytes - sys::PAGE_SIZE) : 0;
      m_allocated_bytes += sys::PAGE_SIZE;
      ++m_allocation_count;
      return reinterpret_cast<std::byte*>(node);
    }

    if (m_allocated_bytes > m_max_bytes || sys::PAGE_SIZE > m_max_bytes - m_allocated_bytes)
        [[unlikely]] {
      return nullptr;
    }

    auto mem = sys::mem::allocate(sys::PAGE_SIZE, sys::AccessFlags::ReadWrite);
    if (!mem) [[unlikely]] {
      return nullptr;
    }

    m_allocated_bytes += sys::PAGE_SIZE;
    ++m_allocation_count;
    return static_cast<std::byte*>(*mem);
  }

  if (bytes > sys::PAGE_SIZE) {
    auto aligned = ulib::maths::align_up_checked(bytes, sys::PAGE_SIZE);
    if (!aligned || m_allocated_bytes > m_max_bytes || *aligned > m_max_bytes - m_allocated_bytes)
        [[unlikely]] {
      return nullptr;
    }

    evict_pool_for(*aligned);

    auto mem = sys::mem::allocate(*aligned, sys::AccessFlags::ReadWrite);
    if (!mem) [[unlikely]] {
      return nullptr;
    }

    m_allocated_bytes += *aligned;
    ++m_allocation_count;
    return static_cast<std::byte*>(*mem);
  }

  if (m_allocated_bytes > m_max_bytes || bytes > m_max_bytes - m_allocated_bytes) [[unlikely]] {
    return nullptr;
  }

  evict_pool_for(bytes);

  void* raw = rt::heap::alloc_aligned(SMALL_ALIGN, bytes);
  if (raw == nullptr) [[unlikely]] {
    return nullptr;
  }

  m_allocated_bytes += bytes;
  ++m_allocation_count;
  return static_cast<std::byte*>(raw);
}

void PageCache::free_aligned(std::byte* ptr, std::size_t bytes) noexcept {
  if (ptr == nullptr) {
    return;
  }

  if (bytes == sys::PAGE_SIZE && m_allocated_bytes >= sys::PAGE_SIZE &&
      m_allocated_bytes <= m_max_bytes && m_pooled_bytes <= m_max_bytes - m_allocated_bytes) {
    auto* node = reinterpret_cast<PooledPage*>(ptr);
    node->next = m_pool_head;
    m_pool_head = node;
    ++m_pool_count;
    m_allocated_bytes -= sys::PAGE_SIZE;
    m_pooled_bytes += sys::PAGE_SIZE;
  } else if (bytes >= sys::PAGE_SIZE) {
    auto aligned = ulib::maths::align_up_checked(bytes, sys::PAGE_SIZE).value_or(bytes);
    (void)sys::mem::unmap(ptr);
    m_allocated_bytes = (m_allocated_bytes >= aligned) ? (m_allocated_bytes - aligned) : 0;
  } else {
    rt::heap::free(ptr);
    m_allocated_bytes = (m_allocated_bytes >= bytes) ? (m_allocated_bytes - bytes) : 0;
  }

  if (m_allocation_count > 0) {
    --m_allocation_count;
  }
}

Runtime::Runtime() noexcept {
  std::array<std::uint64_t, 8> pool{};
  pool[0] = sys::time::now();
  pool[1] = read_tsc();
  pool[2] = sys::proc::id().value_or(0);
  pool[3] = static_cast<std::uint64_t>(sys::thread::id());
  pool[4] = reinterpret_cast<std::uintptr_t>(this);
  pool[5] = reinterpret_cast<std::uintptr_t>(&pool);

  if (has_hw_rdrand()) {
    (void)try_rdrand64(pool[6]);
    (void)try_rdrand64(pool[7]);
  } else {
    pool[6] = read_tsc() ^ 0x9E3779B97F4A7C15ul;
    pool[7] = sys::time::now() ^ 0xBF58476D1CE4E5B9ul;
  }

  ulib::crypto::chacha20::Key seed{};
  ulib::crypto::Blake3::hash_derive_key(seed, "orbis-erebus-runtime-csprng",
                                        std::as_bytes(std::span{pool}));
  m_rng.reseed(seed);
  ulib::crypto::secure_zero(pool);
  ulib::crypto::secure_zero(seed);
}

std::uint64_t Runtime::now_ns() noexcept { return sys::time::now(); }

void Runtime::fill_random(std::span<std::byte> out) noexcept {
  if (!out.empty()) {
    rt::LockGuard guard{m_rng_lock};
    m_rng.fill(out);
  }
}

bool is_orbis_partition(const rt::blk::DeviceInfo& info) noexcept {
  if (info.is_gpt == 0 || info.block_size == 0 || !ulib::maths::is_pow2(info.block_size) ||
      info.block_size > orbis::BLOCK_SIZE) {
    return false;
  }

  if (info.type_guid != orbis::ORBIS_GPT_TYPE_GUID) {
    return false;
  }

  std::uint64_t spb = orbis::BLOCK_SIZE / info.block_size;
  return (info.block_count / spb) >= orbis::MIN_VOLUME_BLOCKS;
}

orbis::Result<bool> is_blank_partition(BlkTransport& transport) noexcept {
  std::uint32_t sec_sz = transport.sector_size();
  if (sec_sz == 0 || !ulib::maths::is_pow2(sec_sz) || sec_sz > orbis::BLOCK_SIZE) [[unlikely]] {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  std::uint32_t spb = orbis::BLOCK_SIZE / sec_sz;
  std::uint64_t total_blocks = transport.total_sectors() / spb;
  if (total_blocks < orbis::MIN_VOLUME_BLOCKS) [[unlikely]] {
    return std::unexpected(orbis::FsError::NoSpace);
  }

  std::array<std::byte, orbis::BLOCK_SIZE> buf{};
  for (std::uint64_t slot_lba : orbis::superblock_slot_lbas(total_blocks)) {
    auto sec_lba = ulib::maths::checked_mul(slot_lba, std::uint64_t{spb});
    if (!sec_lba) [[unlikely]] {
      return std::unexpected(orbis::FsError::OutOfBounds);
    }

    if (auto r = transport.read_sectors(*sec_lba, spb, buf); !r) [[unlikely]] {
      return std::unexpected(r.error());
    }

    if (!is_all_zero(buf)) {
      return false;
    }
  }

  return true;
}
}  // namespace user::orbis_srv
