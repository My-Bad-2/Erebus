#include "crypto/random.hpp"

#include <array>
#include <atomic>
#include <crypto/blake2b.hpp>
#include <crypto/bytes.hpp>

#include "boot/boot.hpp"
#include "drivers/clock.hpp"
#include "hal/hal.hpp"
#include "hal/smp/cpu_info.hpp"
#include "hal/smp/percpu.hpp"
#include "patch/static_call.hpp"
#include "utils/assert.hpp"
#include "utils/lock.hpp"
#include "utils/logger.hpp"

namespace kernel::crypto::random {
namespace {
using namespace klib::literals;
using klib::crypto::Blake2b;
using klib::crypto::ChaChaRng;
using klib::crypto::secure_zero;
namespace chacha20 = klib::crypto::chacha20;

constexpr auto RESEED_INTERVAL = 60_s;
constexpr std::size_t LARGE_REQUEST_BYTES = 256;
constexpr int RDRAND_RETRIES = 10;
constexpr int RDSEED_RETRIES = 64;

constexpr std::uint8_t HW_RDRAND = 1u << 0;
constexpr std::uint8_t HW_RDSEED = 1u << 1;

std::atomic<std::uint8_t> g_hw_sources{0};

[[nodiscard]] bool rdseed64(std::uint64_t& out) noexcept {
  for (int i = 0; i < RDSEED_RETRIES; ++i) {
    bool ok = false;
    asm volatile("rdseed %0" : "=r"(out), "=@ccc"(ok));
    if (ok) return true;

    asm volatile("pause");
  }

  return false;
}

[[nodiscard]] bool rdrand64(std::uint64_t& out) noexcept {
  for (int i = 0; i < RDRAND_RETRIES; ++i) {
    bool ok = false;
    asm volatile("rdrand %0" : "=r"(out), "=@ccc"(ok));
    if (ok) return true;
  }

  return false;
}

[[nodiscard]] bool rdseed_or_rdrand64(std::uint64_t& out) noexcept {
  return rdseed64(out) || rdrand64(out);
}

// Some CPUs report success while returning a constant (all ones on several AMD families after a
// suspend, zero with some microcode). Real output never repeats within a few reads.
template <typename Read>
[[nodiscard]] bool looks_random(Read read) noexcept {
  std::uint64_t prev = 0;
  for (int i = 0; i < 8; ++i) {
    std::uint64_t value = 0;
    if (!read(value) || value == 0 || value == ~0ul || (i != 0 && value == prev)) {
      return false;
    }

    prev = value;
  }

  return true;
}

void detect_hardware() noexcept {
  const hw::CpuInfo* cpu = hw::profile_manager.get_current();
  const bool has_rdrand = cpu->has<hw::Feature::RDRAND>();
  const bool has_rdseed = cpu->has<hw::Feature::RDSEED>();

  const bool rdrand_ok = has_rdrand && looks_random(rdrand64);
  const bool rdseed_ok = has_rdseed && looks_random(rdseed64);

  std::uint8_t sources = 0;
  if (rdrand_ok) sources |= HW_RDRAND;
  if (rdseed_ok) sources |= HW_RDSEED;
  g_hw_sources.store(sources, std::memory_order_relaxed);

  if (has_rdrand && !rdrand_ok) {
    utils::logger::warn("Random: RDRAND returns constant values; not using it.\n");
  }

  if (has_rdseed && !rdseed_ok) {
    utils::logger::warn("Random: RDSEED returns constant values; not using it.\n");
  }
}

std::size_t fill_hw_none(std::span<std::uint64_t>) noexcept { return 0; }

template <auto ReadFn>
std::size_t fill_hw(std::span<std::uint64_t> words) noexcept {
  std::size_t filled = 0;
  for (std::uint64_t& word : words) {
    std::uint64_t value = 0;
    if (ReadFn(value)) {
      word ^= value;
      ++filled;
    }
  }

  return filled;
}

[[nodiscard]] auto select_hw_filler(std::uint8_t sources) noexcept
    -> std::size_t (*)(std::span<std::uint64_t>) noexcept {
  if ((sources & (HW_RDSEED | HW_RDRAND)) == (HW_RDSEED | HW_RDRAND)) {
    return &fill_hw<rdseed_or_rdrand64>;
  }
  if (sources & HW_RDSEED) {
    return &fill_hw<rdseed64>;
  }
  if (sources & HW_RDRAND) {
    return &fill_hw<rdrand64>;
  }
  return &fill_hw_none;
}
}  // namespace

DECLARE_STATIC_CALL(std::size_t, fill_hardware_entropy, std::span<std::uint64_t>);
DEFINE_STATIC_CALL(fill_hardware_entropy, fill_hw_none);

namespace {
[[clang::no_destroy]] Blake2b g_pool{};
[[clang::no_destroy]] ChaChaRng g_base{};

utils::QSpinlock g_pool_lock;
utils::QSpinlock g_base_lock;
utils::QSpinlock g_init_lock;

std::atomic<std::uint64_t> g_generation{0};
std::atomic<std::uint64_t> g_next_reseed_ns{0};

template <typename T>
  requires std::has_unique_object_representations_v<T>
void absorb(Blake2b& pool, const T& value) noexcept {
  pool.update(std::as_bytes(std::span{&value, 1}));
}

void absorb_jitter(Blake2b& pool, int rounds) noexcept {
  std::array<std::uint64_t, 64> samples{};
  std::array<std::uint8_t, 256> scratch{};

  for (int round = 0; round < rounds; ++round) {
    for (std::uint64_t& sample : samples) {
      const std::uint64_t start = hw::read_tsc();
      std::uint64_t x = start;
      for (std::uint64_t i = 0; i < 16 + (start & 15u); ++i) {
        x = x * 6364136223846793005ul + scratch[x >> 56];
        scratch[x & 0xFF] = static_cast<std::uint8_t>(scratch[x & 0xFF] + 1);
      }

      sample = (hw::read_tsc() - start) ^ x;
    }

    absorb(pool, samples);
  }

  secure_zero(samples);
  secure_zero(scratch);
}

// Little of this is secret, but it differs between machines, and some of it between boots.
void absorb_boot_data(Blake2b& pool) noexcept {
  if (const limine_memmap_response* memmap = boot::memmap_request.response) {
    for (std::uint64_t i = 0; i < memmap->entry_count; ++i) {
      absorb(pool, memmap->entries[i]->base);
      absorb(pool, memmap->entries[i]->length);
      absorb(pool, memmap->entries[i]->type);
    }
  }

  if (const limine_executable_address_response* exec = boot::executable_address_request.response) {
    absorb(pool, exec->physical_base);
    absorb(pool, exec->virtual_base);
  }

  if (const limine_hhdm_response* hhdm = boot::hhdm_request.response) {
    absorb(pool, hhdm->offset);
  }

  if (const limine_rsdp_response* rsdp = boot::rsdp_request.response) {
    absorb(pool, rsdp->address);
  }

  absorb(pool, hw::CpuInfo::query(0));
  absorb(pool, hw::CpuInfo::query(1));

  if (hw::CpuInfo::query(0x8000'0000).eax >= 0x8000'0004) {
    for (const std::uint32_t leaf : {0x8000'0002, 0x8000'0003, 0x8000'0004}) {
      absorb(pool, hw::CpuInfo::query(leaf));
    }
  }

  absorb(pool, hw::read_tsc());
}

// Extracts a key while re-keying the pool with the other half of the same digest, so pool states
// before and after neither reveal each other nor the extracted key. Requires g_pool_lock held.
void extract_key_locked(chacha20::Key& key) noexcept {
  std::array<std::byte, Blake2b::MAX_DIGEST_BYTES> digest{};
  g_pool.finalize(digest);
  g_pool = Blake2b{Blake2b::MAX_DIGEST_BYTES, std::span{digest}.first<32>()};

  std::memcpy(key.data(), digest.data() + 32, chacha20::KEY_BYTES);
  secure_zero(digest);
}

void reseed() noexcept {
  std::array<std::uint64_t, 4> fresh{};
  fresh[0] = hw::read_tsc();
  fresh[1] = drivers::SystemClock::now().raw_ns();
  (void)fill_hardware_entropy(fresh);

  chacha20::Key key{};
  {
    utils::IrqSaveGuard guard(g_pool_lock);
    absorb(g_pool, fresh);
    extract_key_locked(key);
  }
  secure_zero(fresh);

  {
    utils::IrqSaveGuard guard(g_base_lock);
    g_base.reseed(key);
    g_generation.fetch_add(1, std::memory_order_release);
  }

  secure_zero(key);
}

void maybe_reseed() noexcept {
  const std::uint64_t now = drivers::SystemClock::now().raw_ns();
  std::uint64_t due = g_next_reseed_ns.load(std::memory_order_relaxed);
  if (now < due) [[likely]] {
    return;
  }

  // Whoever moves the deadline does the reseed; the others carry on with the current key.
  const auto next = now + static_cast<std::uint64_t>(RESEED_INTERVAL.to_ns());
  if (g_next_reseed_ns.compare_exchange_strong(due, next, std::memory_order_relaxed)) {
    reseed();
  }
}
}  // namespace

void initialize() noexcept {
  if (g_generation.load(std::memory_order_acquire) != 0) {
    return;
  }

  std::size_t hardware_words = 0;
  std::uint8_t sources = 0;
  {
    utils::IrqSaveGuard init_guard(g_init_lock);
    if (g_generation.load(std::memory_order_relaxed) != 0) {
      return;
    }

    detect_hardware();
    sources = g_hw_sources.load(std::memory_order_relaxed);

    // Use the selected filler directly because StaticCallPatcher has not run yet.
    std::array<std::uint64_t, 16> hardware{};
    hardware_words = select_hw_filler(sources)(hardware);

    chacha20::Key key{};
    {
      utils::IrqSaveGuard pool_guard(g_pool_lock);
      absorb(g_pool, hardware);
      absorb_jitter(g_pool, hardware_words == 0 ? 16 : 4);
      absorb_boot_data(g_pool);
      extract_key_locked(key);
    }
    secure_zero(hardware);

    const std::uint64_t first_due =
        drivers::SystemClock::now().raw_ns() + static_cast<std::uint64_t>(RESEED_INTERVAL.to_ns());
    g_next_reseed_ns.store(first_due, std::memory_order_relaxed);

    {
      utils::IrqSaveGuard guard(g_base_lock);
      g_base.reseed(key);
      g_generation.fetch_add(1, std::memory_order_release);
    }
    secure_zero(key);
  }

  if (hardware_words != 0) {
    const char* source = ((sources & (HW_RDSEED | HW_RDRAND)) == (HW_RDSEED | HW_RDRAND))
                             ? "RDSEED/RDRAND"
                         : (sources & HW_RDSEED) ? "RDSEED"
                                                 : "RDRAND";
    utils::logger::info("Random: seeded with {} bits from {}, timing jitter and boot data.\n",
                        hardware_words * 64, source);
  } else {
    utils::logger::warn(
        "Random: no usable hardware RNG; seeded from timing jitter and boot data only.\n");
  }
}

void add_entropy(std::span<const std::byte> data) noexcept {
  utils::IrqSaveGuard guard(g_pool_lock);
  g_pool.update(data);
}

void fill(std::span<std::byte> out) noexcept {
  if (out.empty()) {
    return;
  }

  if (g_generation.load(std::memory_order_acquire) == 0) [[unlikely]] {
    initialize();
  }

  if (out.size() > LARGE_REQUEST_BYTES) {
    chacha20::Key key{};
    fill(key);
    ChaChaRng stream_rng{key};
    secure_zero(key);
    stream_rng.fill(out);
    return;
  }

  maybe_reseed();

  utils::IrqDisableGuard irq_off;
  CpuRandomState& cpu = hw::percpu::self()->random;

  const std::uint64_t generation = g_generation.load(std::memory_order_acquire);
  if (cpu.generation != generation) [[unlikely]] {
    chacha20::Key key{};
    {
      utils::IrqSaveGuard guard(g_base_lock);
      g_base.fill(key);
    }

    cpu.generator.reseed(key);
    cpu.generation = generation;
    secure_zero(key);
  }

  cpu.generator.fill(out);
}

std::uint64_t below(std::uint64_t bound) noexcept {
  KASSERT(bound != 0);
  if (bound <= 1) {
    return 0;
  }

  __uint128_t product = static_cast<__uint128_t>(get<std::uint64_t>()) * bound;
  auto low = static_cast<std::uint64_t>(product);
  if (low < bound) [[unlikely]] {
    const std::uint64_t threshold = (std::uint64_t{0} - bound) % bound;
    while (low < threshold) {
      product = static_cast<__uint128_t>(get<std::uint64_t>()) * bound;
      low = static_cast<std::uint64_t>(product);
    }
  }

  return static_cast<std::uint64_t>(product >> 64);
}

bool has_hardware_seed() noexcept { return g_hw_sources.load(std::memory_order_relaxed) != 0; }

void patch_static_calls() noexcept {
  // Runtime looks_random() validation prevents declarative REGISTER_STATIC_CALL_ALT.
  const std::uint8_t sources = g_hw_sources.load(std::memory_order_relaxed);
  if (sources == 0) {
    return;
  }

  (void)patch::StaticCallPatcher::update(&fill_hardware_entropy, select_hw_filler(sources));
}
}  // namespace kernel::crypto::random