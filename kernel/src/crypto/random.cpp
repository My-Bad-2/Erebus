#include "crypto/random.hpp"

#include <array>
#include <atomic>

#include "boot/boot.hpp"
#include "crypto/blake2b.hpp"
#include "crypto/bytes.hpp"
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

constexpr auto RESEED_INTERVAL = 60_s;
constexpr std::size_t LARGE_REQUEST_BYTES = 256;
constexpr int RDRAND_RETRIES = 10;
constexpr int RDSEED_RETRIES = 64;

struct HardwareRng {
  std::atomic<bool> rdseed{false};
  std::atomic<bool> rdrand{false};
};

HardwareRng g_hw{};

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
  const hw::CpuInfo* const cpu = hw::profile_manager.get_current();
  const bool has_rdrand = cpu->has<hw::Feature::RDRAND>();
  const bool has_rdseed = cpu->has<hw::Feature::RDSEED>();

  const bool rdrand_ok = has_rdrand && looks_random(rdrand64);
  const bool rdseed_ok = has_rdseed && looks_random(rdseed64);

  g_hw.rdrand.store(rdrand_ok, std::memory_order_relaxed);
  g_hw.rdseed.store(rdseed_ok, std::memory_order_relaxed);

  if (has_rdrand && !rdrand_ok) {
    utils::logger::warn("Random: RDRAND returns constant values; not using it.\n");
  }

  if (has_rdseed && !rdseed_ok) {
    utils::logger::warn("Random: RDSEED returns constant values; not using it.\n");
  }
}

std::size_t fill_hw_none(std::span<std::uint64_t>) noexcept { return 0; }

std::size_t fill_hw_rdrand(std::span<std::uint64_t> words) noexcept {
  std::size_t filled = 0;
  for (std::uint64_t& word : words) {
    std::uint64_t value = 0;
    if (rdrand64(value)) {
      word ^= value;
      ++filled;
    }
  }

  return filled;
}

std::size_t fill_hw_rdseed(std::span<std::uint64_t> words) noexcept {
  std::size_t filled = 0;
  for (std::uint64_t& word : words) {
    std::uint64_t value = 0;
    if (rdseed64(value)) {
      word ^= value;
      ++filled;
    }
  }

  return filled;
}

std::size_t fill_hw_rdseed_or_rdrand(std::span<std::uint64_t> words) noexcept {
  std::size_t filled = 0;
  for (std::uint64_t& word : words) {
    std::uint64_t value = 0;
    if (rdseed64(value) || rdrand64(value)) {
      word ^= value;
      ++filled;
    }
  }

  return filled;
}
}  // namespace

DECLARE_STATIC_CALL(std::size_t, fill_hardware_entropy, std::span<std::uint64_t>);
DEFINE_STATIC_CALL(fill_hardware_entropy, fill_hw_none);

namespace {
// Fills `words` from RDSEED/RDRAND, using direct flags before StaticCallPatcher runs.
std::size_t read_hardware(std::span<std::uint64_t> words) noexcept {
  return fill_hardware_entropy(words);
}

std::size_t read_hardware_initial(std::span<std::uint64_t> words) noexcept {
  if (g_hw.rdseed.load(std::memory_order_relaxed)) {
    return g_hw.rdrand.load(std::memory_order_relaxed) ? fill_hw_rdseed_or_rdrand(words)
                                                       : fill_hw_rdseed(words);
  }

  return g_hw.rdrand.load(std::memory_order_relaxed) ? fill_hw_rdrand(words) : 0;
}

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

void absorb_jitter(Blake2b& pool, const int rounds) noexcept {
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

// A key from the pool. The pool then carries on keyed with the other half of the same digest,
// so neither the key and the pool states before it, nor those after, reveal one another.
void extract_key(chacha20::Key& key) noexcept {
  std::array<std::byte, Blake2b::MAX_DIGEST_BYTES> digest{};
  {
    utils::IrqSaveGuard guard(g_pool_lock);
    g_pool.finalize(digest);
    g_pool = Blake2b{Blake2b::MAX_DIGEST_BYTES, std::span{digest}.first<32>()};
  }

  klib::memcpy(key.data(), digest.data() + 32, chacha20::KEY_BYTES);
  secure_zero(digest);
}

void reseed() noexcept {
  std::array<std::uint64_t, 4> fresh{};
  fresh[0] = hw::read_tsc();
  fresh[1] = drivers::SystemClock::now().raw_ns();
  (void)read_hardware(fresh);
  add_entropy(std::as_bytes(std::span{fresh}));
  secure_zero(fresh);

  chacha20::Key key{};
  extract_key(key);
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

  std::size_t hardware_words;
  {
    utils::IrqSaveGuard init_guard(g_init_lock);
    if (g_generation.load(std::memory_order_relaxed) != 0) {
      return;
    }

    detect_hardware();

    std::array<std::uint64_t, 16> hardware{};
    hardware_words = read_hardware_initial(hardware);
    {
      utils::IrqSaveGuard pool_guard(g_pool_lock);
      absorb(g_pool, hardware);
      absorb_jitter(g_pool, hardware_words == 0 ? 16 : 4);
      absorb_boot_data(g_pool);
    }

    secure_zero(hardware);

    const std::uint64_t first_due =
        drivers::SystemClock::now().raw_ns() + static_cast<std::uint64_t>(RESEED_INTERVAL.to_ns());
    g_next_reseed_ns.store(first_due, std::memory_order_relaxed);

    // Publishes g_generation == 1 with release ordering after g_hw and g_next_reseed_ns.
    (void)read_hardware_initial(std::span<std::uint64_t>{});
    chacha20::Key key{};
    extract_key(key);
    {
      utils::IrqSaveGuard guard(g_base_lock);
      g_base.reseed(key);
      g_generation.fetch_add(1, std::memory_order_release);
    }
    secure_zero(key);
  }

  if (hardware_words != 0) {
    const bool has_rdseed = g_hw.rdseed.load(std::memory_order_relaxed);
    const bool has_rdrand = g_hw.rdrand.load(std::memory_order_relaxed);
    const char* source = (has_rdseed && has_rdrand) ? "RDSEED/RDRAND"
                         : has_rdseed               ? "RDSEED"
                                                    : "RDRAND";
    utils::logger::info("Random: seeded with {} bits from {}, timing jitter and boot data.\n",
                        hardware_words * 64, source);
  } else {
    utils::logger::warn(
        "Random: no usable hardware RNG; seeded from timing jitter and boot data only.\n");
  }
}

void add_entropy(const std::span<const std::byte> data) noexcept {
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

bool has_hardware_seed() noexcept {
  return g_hw.rdseed.load(std::memory_order_relaxed) || g_hw.rdrand.load(std::memory_order_relaxed);
}

void patch_static_calls() noexcept {
  const bool has_rdseed = g_hw.rdseed.load(std::memory_order_relaxed);
  const bool has_rdrand = g_hw.rdrand.load(std::memory_order_relaxed);
  if (!has_rdseed && !has_rdrand) {
    return;
  }

  auto* target = &fill_hw_none;
  if (has_rdseed && has_rdrand) {
    target = &fill_hw_rdseed_or_rdrand;
  } else if (has_rdseed) {
    target = &fill_hw_rdseed;
  } else {
    target = &fill_hw_rdrand;
  }

  const std::array ops{patch::make_patch_op(&fill_hardware_entropy, target)};
  (void)patch::StaticCallPatcher::patch(ops);
}
}  // namespace kernel::crypto::random
