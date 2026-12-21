module erebus.svc.orbis;

import erebus.base;
import erebus.crypto;
import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.sys;
import erebus.vfs_server;
import std;

namespace user::orbis_srv {
namespace {
constexpr std::size_t MAX_PIPELINE_SLOTS = 4;

struct PendingSlot {
  std::uint64_t tag{0};
  std::size_t dst_off{0};
  std::size_t buf_off{0};
  std::size_t bytes{0};
  std::uint32_t expected_blocks{0};
  bool active{false};
};

[[nodiscard]] bool has_hw_rdrand() noexcept {
  std::uint32_t eax = 1;
  std::uint32_t ebx = 0;
  std::uint32_t ecx = 0;
  std::uint32_t edx = 0;
  asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
  return (ecx & (1u << 30)) != 0;
}

[[nodiscard]] bool try_rdrand64(std::uint64_t& out) noexcept {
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

[[nodiscard]] constexpr orbis::FsError map_blk_error(sys::Error err) noexcept {
  switch (err) {
    case sys::Error::AccessDenied:
      return orbis::FsError::ReadOnlyVolume;
    case sys::Error::OutOfBounds:
      return orbis::FsError::OutOfBounds;
    case sys::Error::OutOfMemory:
      return orbis::FsError::OutOfMemory;
    default:
      return orbis::FsError::IoError;
  }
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

BlkTransport::BlkTransport(BlkTransport&& other) noexcept
    : m_driver_ep(std::move(other.m_driver_ep)),
      m_info(other.m_info),
      m_queue(std::move(other.m_queue)),
      m_io_vmo(std::move(other.m_io_vmo)),
      m_io_buf(std::exchange(other.m_io_buf, nullptr)),
      m_io_buf_bytes(std::exchange(other.m_io_buf_bytes, 0)),
      m_buf_id(std::exchange(other.m_buf_id, 0)),
      m_next_tag(std::exchange(other.m_next_tag, 1)) {}

BlkTransport& BlkTransport::operator=(BlkTransport&& other) noexcept {
  if (this != &other) {
    close();
    m_driver_ep = std::move(other.m_driver_ep);
    m_info = other.m_info;
    m_queue = std::move(other.m_queue);
    m_io_vmo = std::move(other.m_io_vmo);
    m_io_buf = std::exchange(other.m_io_buf, nullptr);
    m_io_buf_bytes = std::exchange(other.m_io_buf_bytes, 0);
    m_buf_id = std::exchange(other.m_buf_id, 0);
    m_next_tag = std::exchange(other.m_next_tag, 1);
  }

  return *this;
}

sys::Result<BlkTransport> BlkTransport::open(rt::blk::OpenedDevice opened,
                                             std::size_t io_window_bytes) noexcept {
  rt::UniqueCap driver_ep{opened.driver_ep};
  if (driver_ep.get().is_null() || opened.local_device_id == 0 || opened.info.block_size == 0 ||
      !ulib::maths::is_pow2(opened.info.block_size) || opened.info.block_size > orbis::BLOCK_SIZE)
      [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t sectors_per_block = orbis::BLOCK_SIZE / opened.info.block_size;
  if (opened.info.block_count < sectors_per_block) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::size_t clamped = std::max(io_window_bytes, std::size_t{orbis::BLOCK_SIZE});
  auto window_aligned = ulib::maths::align_up_checked(clamped, sys::PAGE_SIZE);
  if (!window_aligned || *window_aligned == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::size_t window_bytes = *window_aligned;
  std::size_t window_pages = window_bytes / sys::PAGE_SIZE;

  auto vmo = sys::cap::create_vmo(window_bytes);
  if (!vmo) [[unlikely]] {
    return std::unexpected(vmo.error());
  }

  rt::UniqueCap io_vmo{*vmo};
  auto mapped = sys::mem::map_object(io_vmo.get(), sys::AccessFlags::ReadWrite, 0, window_pages);
  if (!mapped) [[unlikely]] {
    return std::unexpected(mapped.error());
  }

  auto* io_buf = static_cast<std::byte*>(*mapped);
  auto client = rt::blk::DriverClient{driver_ep.get()};
  auto buf_id = client.register_buffer(io_vmo.get(), window_bytes, /*writable=*/true);
  if (!buf_id) [[unlikely]] {
    (void)sys::mem::unmap(io_buf);
    return std::unexpected(buf_id.error());
  }

  auto queue = rt::blk::QueueSession::open(driver_ep.get(), opened.local_device_id);
  if (!queue) [[unlikely]] {
    (void)client.unregister_buffer(*buf_id);
    (void)sys::mem::unmap(io_buf);
    return std::unexpected(queue.error());
  }

  return BlkTransport{
      std::move(driver_ep), opened.info, std::move(*queue), std::move(io_vmo), io_buf,
      window_bytes,         *buf_id,
  };
}

void BlkTransport::close() noexcept {
  m_queue.close();

  if (!m_driver_ep.get().is_null() && m_buf_id != 0) {
    (void)rt::blk::DriverClient{m_driver_ep.get()}.unregister_buffer(m_buf_id);
    m_buf_id = 0;
  }

  if (m_io_buf != nullptr) {
    (void)sys::mem::unmap(m_io_buf);
    m_io_buf = nullptr;
    m_io_buf_bytes = 0;
  }

  m_io_vmo.reset();
  m_driver_ep.reset();
}

orbis::Result<void> BlkTransport::submit_and_verify(const rt::blk::SqEntry& sqe,
                                                    std::uint32_t expected_blocks) noexcept {
  auto cqe = m_queue.submit_sync(sqe);
  if (!cqe) [[unlikely]] {
    return std::unexpected(map_blk_error(cqe.error()));
  }

  if (cqe->user_data != sqe.user_data) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (cqe->status != sys::Error::Success) [[unlikely]] {
    return std::unexpected(map_blk_error(cqe->status));
  }

  if (expected_blocks != 0 && cqe->transferred_blocks != expected_blocks) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  return {};
}

orbis::Result<void> BlkTransport::read_sectors(std::uint64_t lba, std::uint32_t count,
                                               std::span<std::byte> out) noexcept {
  if (!is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (count == 0) {
    return {};
  }

  auto end_lba = ulib::maths::checked_add(lba, static_cast<std::uint64_t>(count));
  auto total_bytes = ulib::maths::checked_mul<std::uint64_t>(count, m_info.block_size);
  if (!end_lba || *end_lba > m_info.block_count || !total_bytes || out.size() < *total_bytes)
      [[unlikely]] {
    return std::unexpected(orbis::FsError::OutOfBounds);
  }

  std::size_t total_window_sectors = m_io_buf_bytes / m_info.block_size;
  if (total_window_sectors == 0) [[unlikely]] {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  std::size_t slot_count =
      (count > total_window_sectors && total_window_sectors >= MAX_PIPELINE_SLOTS)
          ? MAX_PIPELINE_SLOTS
          : 1;
  auto slot_sectors = static_cast<std::uint32_t>(std::min<std::size_t>(
      total_window_sectors / slot_count, std::numeric_limits<std::uint32_t>::max()));
  std::size_t slot_stride = std::size_t{slot_sectors} * m_info.block_size;

  std::array<PendingSlot, MAX_PIPELINE_SLOTS> inflight{};
  std::size_t active = 0;
  std::uint32_t remaining = count;
  std::uint64_t cur_lba = lba;
  std::size_t dst_off = 0;
  orbis::FsError first_err = orbis::FsError::Ok;

  while (remaining > 0 || active > 0) {
    // Submit a wave of up to slot_count SQEs and ring the doorbell once.
    std::size_t submitted = 0;
    for (std::size_t s = 0; s < slot_count && remaining > 0 && first_err == orbis::FsError::Ok;
         ++s) {
      if (inflight[s].active) {
        continue;
      }

      std::uint32_t chunk = std::min(remaining, slot_sectors);
      std::size_t chunk_bytes = std::size_t{chunk} * m_info.block_size;
      std::uint64_t tag = m_next_tag++;

      rt::blk::SqEntry sqe{
          .user_data = tag,
          .lba = cur_lba,
          .count = chunk,
          .buf_id = m_buf_id,
          .buf_offset = static_cast<std::uint32_t>(s * slot_stride),
          .op = rt::blk::IoOp::Read,
          .flags = rt::blk::IoFlags::None,
      };

      bool is_last_in_wave = (remaining == chunk) || (active + 1 == slot_count);
      auto pushed = m_queue.submit(sqe, is_last_in_wave);
      if (!pushed || !*pushed) [[unlikely]] {
        first_err = pushed ? orbis::FsError::IoError : map_blk_error(pushed.error());
        break;
      }

      inflight[s] = PendingSlot{
          .tag = tag,
          .dst_off = dst_off,
          .buf_off = s * slot_stride,
          .bytes = chunk_bytes,
          .expected_blocks = chunk,
          .active = true,
      };
      ++active;
      ++submitted;
      cur_lba += chunk;
      dst_off += chunk_bytes;
      remaining -= chunk;
    }

    if (submitted == 0 && active == 0) {
      break;
    }

    auto cqe = m_queue.wait_complete();
    if (!cqe) [[unlikely]] {
      return std::unexpected(map_blk_error(cqe.error()));
    }

    bool matched = false;
    for (std::size_t s = 0; s < slot_count; ++s) {
      if (!inflight[s].active || inflight[s].tag != cqe->user_data) {
        continue;
      }

      matched = true;
      inflight[s].active = false;
      --active;

      if (cqe->status != sys::Error::Success) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = map_blk_error(cqe->status);
        }
      } else if (cqe->transferred_blocks != inflight[s].expected_blocks) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = orbis::FsError::IoError;
        }
      } else if (first_err == orbis::FsError::Ok) {
        std::memcpy(out.data() + inflight[s].dst_off, m_io_buf + inflight[s].buf_off,
                    inflight[s].bytes);
      }

      break;
    }

    if (!matched && first_err == orbis::FsError::Ok) [[unlikely]] {
      first_err = orbis::FsError::IoError;
    }
  }

  return first_err == orbis::FsError::Ok ? orbis::Result<void>{} : std::unexpected(first_err);
}

orbis::Result<void> BlkTransport::write_sectors(std::uint64_t lba, std::uint32_t count,
                                                std::span<const std::byte> in, bool fua) noexcept {
  if (!is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (is_read_only()) [[unlikely]] {
    return std::unexpected(orbis::FsError::ReadOnlyVolume);
  }

  if (count == 0) {
    return {};
  }

  auto end_lba = ulib::maths::checked_add<std::uint64_t>(lba, count);
  auto total_bytes = ulib::maths::checked_mul<std::uint64_t>(count, m_info.block_size);
  if (!end_lba || *end_lba > m_info.block_count || !total_bytes || in.size() < *total_bytes)
      [[unlikely]] {
    return std::unexpected(orbis::FsError::OutOfBounds);
  }

  bool hw_fua = rt::blk::has_flag(m_info.flags, rt::blk::DeviceFlags::SupportsFua);
  auto io_flags = (fua && hw_fua) ? rt::blk::IoFlags::Fua : rt::blk::IoFlags::None;

  std::size_t total_window_sectors = m_io_buf_bytes / m_info.block_size;
  if (total_window_sectors == 0) [[unlikely]] {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  std::size_t slot_count =
      (count > total_window_sectors && total_window_sectors >= MAX_PIPELINE_SLOTS)
          ? MAX_PIPELINE_SLOTS
          : 1;
  auto slot_sectors = static_cast<std::uint32_t>(std::min<std::size_t>(
      total_window_sectors / slot_count, std::numeric_limits<std::uint32_t>::max()));
  std::size_t slot_stride = std::size_t{slot_sectors} * m_info.block_size;

  std::array<PendingSlot, MAX_PIPELINE_SLOTS> inflight{};
  std::size_t active = 0;
  std::uint32_t remaining = count;
  std::uint64_t cur_lba = lba;
  std::size_t src_off = 0;
  orbis::FsError first_err = orbis::FsError::Ok;

  while (remaining > 0 || active > 0) {
    std::size_t submitted = 0;
    for (std::size_t s = 0; s < slot_count && remaining > 0 && first_err == orbis::FsError::Ok;
         ++s) {
      if (inflight[s].active) {
        continue;
      }

      std::uint32_t chunk = std::min(remaining, slot_sectors);
      std::size_t chunk_bytes = std::size_t{chunk} * m_info.block_size;
      std::size_t buf_off = s * slot_stride;
      std::memcpy(m_io_buf + buf_off, in.data() + src_off, chunk_bytes);

      std::uint64_t tag = m_next_tag++;
      rt::blk::SqEntry sqe{
          .user_data = tag,
          .lba = cur_lba,
          .count = chunk,
          .buf_id = m_buf_id,
          .buf_offset = static_cast<std::uint32_t>(buf_off),
          .op = rt::blk::IoOp::Write,
          .flags = io_flags,
      };

      bool is_last_in_wave = (remaining == chunk) || (active + 1 == slot_count);
      auto pushed = m_queue.submit(sqe, is_last_in_wave);
      if (!pushed || !*pushed) [[unlikely]] {
        first_err = pushed ? orbis::FsError::IoError : map_blk_error(pushed.error());
        break;
      }

      inflight[s] = PendingSlot{
          .tag = tag,
          .expected_blocks = chunk,
          .active = true,
      };
      ++active;
      ++submitted;
      cur_lba += chunk;
      src_off += chunk_bytes;
      remaining -= chunk;
    }

    if (submitted == 0 && active == 0) {
      break;
    }

    auto cqe = m_queue.wait_complete();
    if (!cqe) [[unlikely]] {
      return std::unexpected(map_blk_error(cqe.error()));
    }

    bool matched = false;
    for (std::size_t s = 0; s < slot_count; ++s) {
      if (!inflight[s].active || inflight[s].tag != cqe->user_data) {
        continue;
      }

      matched = true;
      inflight[s].active = false;
      --active;

      if (cqe->status != sys::Error::Success) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = map_blk_error(cqe->status);
        }
      } else if (cqe->transferred_blocks != inflight[s].expected_blocks) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = orbis::FsError::IoError;
        }
      }

      break;
    }

    if (!matched && first_err == orbis::FsError::Ok) [[unlikely]] {
      first_err = orbis::FsError::IoError;
    }
  }

  if (first_err != orbis::FsError::Ok) [[unlikely]] {
    return std::unexpected(first_err);
  }

  // Emulate FUA durability via explicit flush when the device lacks native FUA.
  if (fua && !hw_fua) {
    return flush();
  }

  return {};
}

orbis::Result<void> BlkTransport::flush() noexcept {
  if (!is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (is_read_only()) [[unlikely]] {
    return std::unexpected(orbis::FsError::ReadOnlyVolume);
  }

  if (!rt::blk::has_flag(m_info.flags, rt::blk::DeviceFlags::SupportsFlush)) {
    return {};
  }

  rt::blk::SqEntry sqe{
      .user_data = m_next_tag++,
      .lba = 0,
      .count = 0,
      .buf_id = 0,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Flush,
      .flags = rt::blk::IoFlags::None,
  };

  return submit_and_verify(sqe, 0);
}

orbis::Result<void> BlkTransport::discard(std::uint64_t lba, std::uint32_t count) noexcept {
  if (!is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (is_read_only()) [[unlikely]] {
    return std::unexpected(orbis::FsError::ReadOnlyVolume);
  }

  if (count == 0 || !rt::blk::has_flag(m_info.flags, rt::blk::DeviceFlags::SupportsDiscard)) {
    return {};
  }

  auto end_lba = ulib::maths::checked_add(lba, static_cast<std::uint64_t>(count));
  if (!end_lba || *end_lba > m_info.block_count) [[unlikely]] {
    return std::unexpected(orbis::FsError::OutOfBounds);
  }

  rt::blk::SqEntry sqe{
      .user_data = m_next_tag++,
      .lba = lba,
      .count = count,
      .buf_id = 0,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Discard,
      .flags = rt::blk::IoFlags::None,
  };

  return submit_and_verify(sqe, 0);
}

void PageCache::evict_pool_for(std::size_t needed) noexcept {
  while (m_pool_count > 0) {
    if (m_allocated_bytes <= m_max_bytes && m_pooled_bytes <= m_max_bytes - m_allocated_bytes &&
        needed <= (m_max_bytes - m_allocated_bytes) - m_pooled_bytes) {
      return;
    }

    std::byte* page = m_page_pool[--m_pool_count];
    m_page_pool[m_pool_count] = nullptr;
    m_pooled_bytes = (m_pooled_bytes >= sys::PAGE_SIZE) ? (m_pooled_bytes - sys::PAGE_SIZE) : 0;
    (void)sys::mem::unmap(page);
  }
}

void PageCache::purge_pool() noexcept {
  while (m_pool_count > 0) {
    std::byte* page = m_page_pool[--m_pool_count];
    m_page_pool[m_pool_count] = nullptr;
    (void)sys::mem::unmap(page);
  }

  m_pooled_bytes = 0;
}

std::byte* PageCache::alloc_aligned(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return nullptr;
  }

  if (bytes == sys::PAGE_SIZE) {
    if (m_pool_count > 0) {
      std::byte* page = m_page_pool[--m_pool_count];
      m_page_pool[m_pool_count] = nullptr;
      m_pooled_bytes = (m_pooled_bytes >= sys::PAGE_SIZE) ? (m_pooled_bytes - sys::PAGE_SIZE) : 0;
      m_allocated_bytes += sys::PAGE_SIZE;
      ++m_allocation_count;
      return page;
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

  if (bytes == sys::PAGE_SIZE && m_pool_count < PAGE_POOL_CAPACITY &&
      m_allocated_bytes >= sys::PAGE_SIZE && m_allocated_bytes <= m_max_bytes &&
      m_pooled_bytes <= m_max_bytes - m_allocated_bytes) {
    m_page_pool[m_pool_count++] = ptr;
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
