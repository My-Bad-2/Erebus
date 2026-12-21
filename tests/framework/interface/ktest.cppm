module;

#include <macros/compiler.h>

export module erebus.ktest;

import std;
export import erebus.format;

/// @file ktest.cppm
/// @brief The test framework, in the kernel and in user space alike.
///
/// Tests are built into two test images, each of which boots like the real thing and runs its
/// tests instead of carrying on:
///
///  - kernel_test, the kernel with tests/kernel/ and tests/klib/ built in, which runs them on the
///    BSP and, for KTEST_ALL_CPUS(), on every CPU at once;
///  - user_test, the root task with tests/user/ and tests/klib/ built in, which runs them in ring 3
///    and, for KTEST_ALL_CPUS(), on several threads at once (see MAX_USER_PARTICIPANTS).
///
/// So klib's tests run twice, once against klib as the kernel builds it, and once against the
/// copy user code gets, which is compiled for a different ABI. The test kernel starts the user
/// image as its root task once its own tests are through, waits for it, and counts its exit status
/// as one more result. Results go to the serial console, the user image's through DebugLog:
///
///     ktest: running 665 tests on 4 CPUs
///     ktest: pass Maths.align_up_rounds_up (0 ms)
///     ...
///     [INF] [root_task:50]      | utest: running 190 tests
///     [INF] [root_task:50]      | utest: pass Endpoint.six_words_go_across_in_registers (0 ms)
///     [INF] [root_task:50]      | utest: 190 passed, 0 failed, 0 skipped
///     ktest: pass UserSpace.every_user_test_passes (402 ms)
///     ktest: 658 passed, 0 failed, 7 skipped
///     ktest: ALL PASSED
///
/// Run under QEMU with an isa-debug-exit device, the test kernel then ends QEMU with exit status 1
/// if everything passed and 3 if not.
///
/// @code
/// KTEST(Maths, align_up_rounds_up) {
///   KEXPECT_EQ(klib::maths::align_up(0x1234u, 0x1000u), 0x2000u);
/// }
///
/// // The body runs on every participant at once; `cpu` is the one running it, the BSP or the
/// // first thread being 0.
/// KTEST_ALL_CPUS(QSpinlock, keeps_a_counter_exact, cpu) {
///   hammer(g_lock, g_counter);
///   ktest::sync_cpus();  // nobody goes on until every participant got here
///   KEXPECT_EQ(g_counter, ROUNDS * ktest::cpu_count());
/// }
/// @endcode
///
/// KEXPECT_*() report a failure and let the test carry on. KREQUIRE_*() report it and return
/// from the test body, so they belong in the body itself, not in helpers or lambdas.
/// KTEST_SKIP() ends a test that cannot run on this machine, such as a two-CPU test on one.
///
/// Tests run in the order the linker placed them, file by file, except that KTEST_LAST() tests
/// come after all the others, the user image included: they are for tests that leave the machine
/// changed for good. Every test runs in thread context with interrupts enabled; in the kernel, a
/// failed KASSERT, a fault or a hang stops the whole run, which the scripts that boot the image
/// report as a failure, and in user space, a fault ends the image, which fails the run the same
/// way.
///
/// The kernel's tests live in namespace kernel::testing and the user image's in user::testing,
/// each of which has the framework's names in it; klib's, which both build, in ktest itself.

// The registration of one test: its body, and an entry in the ktest_cases section that the
// runner walks. The section is named like a C identifier so that lld never folds two entries.

/// @brief Defines a test that runs on one CPU or thread while the others wait.

/// @brief Defines a test whose body runs on every participant at the same time. `cpu` names the
///        parameter that holds which one is running it; the BSP, or the first thread, is 0.

/// @brief A KTEST() that runs after every other test, for one that leaves the machine changed.

/// @brief A KTEST() that runs after KTEST_LAST() tests, for tests that halt other CPUs.

/// @brief Fails the test if `cond` is false.

/// @brief Fails the test unless the two strings are equal. Null pointers count as "(null)".

/// @brief Fails the test unless the two byte ranges are equal, and says where they first
///        differ.

// KREQUIRE_*: the same, then out of the test body.

// Tests the condition itself, so that the early return is plain to see for static analysis:
// `KREQUIRE(r.has_value());` makes the `*r` that follows provably safe.

/// @brief Ends the test as skipped, saying why. Only in the test body itself.

export namespace ktest {
/// @brief The most threads a KTEST_ALL_CPUS() body runs on in user space: one per online CPU, as
///        sys::thread::cpu_count() says, up to this.
inline constexpr std::uint32_t MAX_USER_PARTICIPANTS = 64;

/// @brief What a run of tests came to.
struct Totals {
  std::uint32_t passed{0};
  std::uint32_t failed{0};
  std::uint32_t skipped{0};

  constexpr Totals& operator+=(const Totals& other) noexcept {
    passed += other.passed;
    failed += other.failed;
    skipped += other.skipped;
    return *this;
  }
};

/// @brief How many participants run the current test: all of them for KTEST_ALL_CPUS(), else 1.
[[nodiscard]] std::uint32_t cpu_count() noexcept;

/// @brief Waits until every participant in the current test has called it, as often as this one.
///
/// A participant that leaves the test early, through KREQUIRE_*() say, no longer counts, so the
/// others do not wait for it forever. Does nothing in a test that runs on one.
void sync_cpus() noexcept;

/// @brief A small, fast, deterministic generator (xorshift64), for test data. Not random enough
///        for anything else.
class Rng {
  std::uint64_t m_state;

 public:
  constexpr explicit Rng(std::uint64_t seed) noexcept
      : m_state(seed != 0 ? seed : 0x9E37'79B9'7F4A'7C15ull) {}

  constexpr std::uint64_t next() noexcept {
    m_state ^= m_state << 13;
    m_state ^= m_state >> 7;
    m_state ^= m_state << 17;
    return m_state;
  }

  /// @brief A value in [0, `bound`), very slightly biased. `bound` must not be 0.
  constexpr std::uint64_t below(std::uint64_t bound) noexcept { return next() % bound; }
};

// The checks return whether they held, which KREQUIRE_*() use, and KEXPECT_*() ignore.
namespace detail {
enum class Mode : std::uint8_t { Bsp, AllCpus };
enum class Order : std::uint8_t { Normal, Last, Destructive };

struct TestCase {
  const char* suite;
  const char* name;
  void (*body)(std::uint32_t cpu) noexcept;
  Mode mode;
  Order order;
};

enum class Op : std::uint8_t { Eq, Ne, Lt, Le, Gt, Ge };

/// @brief Counts a failure of the current test and prints `message` with where it happened.
void fail(std::source_location where, std::string_view message) noexcept;

/// @brief Marks the current test skipped, for `reason`.
void skip(const char* reason) noexcept;

/// @brief Formats a failure message into a buffer of its own, then fail()s with it.
template <typename... Args>
void fail_with(std::source_location where, KLIB_NAMESPACE::format_string<Args...> fmt,
               Args&&... args) noexcept {
  char text[384];
  KLIB_NAMESPACE::kprint(text, sizeof(text), fmt, std::forward<Args>(args)...);
  fail(where, text);
}

inline bool check(bool ok, const char* expr, std::source_location where) noexcept {
  if (!ok) [[unlikely]] {
    fail_with(where, "expected {}", expr);
  }

  return ok;
}

// Integers of any signedness compare by value, as std::cmp_equal() and friends do; characters
// and bool are left to the operators, which std::cmp_*() refuse.
template <typename T>
concept PlainInteger = std::integral<T> && !std::same_as<T, bool> && !std::same_as<T, char> &&
                       !std::same_as<T, wchar_t> && !std::same_as<T, char8_t> &&
                       !std::same_as<T, char16_t> && !std::same_as<T, char32_t>;

template <Op op, typename A, typename B>
[[nodiscard]] constexpr bool holds(const A& a, const B& b) noexcept {
  using PlainA = std::remove_cv_t<A>;
  using PlainB = std::remove_cv_t<B>;
  if constexpr (PlainInteger<PlainA> && PlainInteger<PlainB>) {
    // Read once, as the unqualified type: the value may be volatile.
    PlainA x = a;
    PlainB y = b;
    if constexpr (op == Op::Eq) return std::cmp_equal(x, y);
    if constexpr (op == Op::Ne) return std::cmp_not_equal(x, y);
    if constexpr (op == Op::Lt) return std::cmp_less(x, y);
    if constexpr (op == Op::Le) return std::cmp_less_equal(x, y);
    if constexpr (op == Op::Gt) return std::cmp_greater(x, y);
    if constexpr (op == Op::Ge) return std::cmp_greater_equal(x, y);
  } else {
    if constexpr (op == Op::Eq) return a == b;
    if constexpr (op == Op::Ne) return a != b;
    if constexpr (op == Op::Lt) return a < b;
    if constexpr (op == Op::Le) return a <= b;
    if constexpr (op == Op::Gt) return a > b;
    if constexpr (op == Op::Ge) return a >= b;
  }
}

[[nodiscard]] constexpr std::string_view spelling(Op op) noexcept {
  constexpr std::string_view names[] = {"==", "!=", "<", "<=", ">", ">="};
  return names[std::to_underlying(op)];
}

template <Op op, typename A, typename B>
bool compare(const A& a, const B& b, const char* expr_a, const char* expr_b,
             std::source_location where) noexcept {
  bool ok = holds<op>(a, b);
  if (!ok) [[unlikely]] {
    fail_with(where, "expected {} {} {}, but {} is {} and {} is {}", expr_a, spelling(op), expr_b,
              expr_a, a, expr_b, b);
  }

  return ok;
}

bool compare_strings(std::string_view a, std::string_view b, const char* expr_a, const char* expr_b,
                     std::source_location where) noexcept;

inline bool compare_strings(const char* a, const char* b, const char* expr_a, const char* expr_b,
                            std::source_location where) noexcept {
  return compare_strings(a ? std::string_view{a} : "(null)", b ? std::string_view{b} : "(null)",
                         expr_a, expr_b, where);
}

bool compare_byte_spans(std::span<const std::byte> a, std::span<const std::byte> b,
                        const char* expr_a, const char* expr_b,
                        std::source_location where) noexcept;

/// @brief Compares the bytes of two spans of anything trivially copyable, of any extent.
template <typename T, std::size_t N, typename U, std::size_t M>
  requires std::is_trivially_copyable_v<T> && std::is_trivially_copyable_v<U>
bool compare_bytes(std::span<T, N> a, std::span<U, M> b, const char* expr_a, const char* expr_b,
                   std::source_location where) noexcept {
  return compare_byte_spans(std::as_bytes(a), std::as_bytes(b), expr_a, expr_b, where);
}
}  // namespace detail

}  // namespace ktest

// Between the runner's shared part (ktest.cpp) and the place it runs in: kernel.cpp for the test
// kernel, user.cpp for the user test image. Each image links ktest.cpp and one of those two.

// What the place supplies.
export namespace ktest::platform {
/// The first word of every line the runner prints: "ktest" in the kernel, "utest" in user space,
/// so that a log says which side wrote what.
[[nodiscard]] std::string_view name() noexcept;

/// What a participant of a KTEST_ALL_CPUS() test is called in a failure: "CPU" or "thread".
[[nodiscard]] std::string_view participant_kind() noexcept;

/// Which participant the caller is. Only asked while a test runs on more than one.
[[nodiscard]] std::uint32_t participant() noexcept;

/// Writes @p line, which ends in a newline, to the console in one piece.
void write(std::string_view line) noexcept;

/// Nanoseconds since some fixed point, for how long a test took.
[[nodiscard]] std::uint64_t now_ns() noexcept;

/// Runs @p test's body on every participant at once, and returns once each is done with it.
void run_everywhere(const detail::TestCase& test) noexcept;
}  // namespace ktest::platform

// What the shared part gives each place.
export namespace ktest::detail {
/// Every test registered in this image.
[[nodiscard]] std::span<const TestCase> registered_tests() noexcept;

/// Runs, one after another, every registered test of @p order, and prints a line for each.
[[nodiscard]] Totals run_tests(Order order) noexcept;

/// Runs one test that is not registered, but made up by the place, the user image's run say:
/// @p body fails or skips it the way a test body would.
[[nodiscard]] Totals run_one(const TestCase& test) noexcept;

/// Prints the totals, then the verdict: ALL PASSED or FAILED.
void report(const Totals& totals) noexcept;

/// Formats a line, with the place's name and a colon first, and writes it. A line too long for
/// the buffer still ends in a newline, in place of its last character.
template <typename... Args>
void print(KLIB_NAMESPACE::format_string<Args...> fmt, Args&&... args) noexcept {
  char line[512];
  KLIB_NAMESPACE::StringBuffer sink{line, sizeof(line)};
  sink.append(platform::name());
  sink.append(": ");
  KLIB_NAMESPACE::format_to(sink, fmt, std::forward<Args>(args)...);

  std::span<char> text = sink.active_span();
  if (!text.empty() && text.back() != '\n') {
    if (std::span<char> slot = sink.advance(1); !slot.empty()) {
      slot.front() = '\n';
    } else {
      text.back() = '\n';
    }
  }

  platform::write(sink.view());
}
}  // namespace ktest::detail

export namespace ktest::bench {
[[nodiscard, gnu::always_inline]] inline std::uint64_t rdtsc_ordered() noexcept {
  std::uint32_t lo = 0;
  std::uint32_t hi = 0;
  asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
  return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

template <typename T>
[[gnu::always_inline]] inline void do_not_optimize(const T& value) noexcept {
  if constexpr (sizeof(T) <= sizeof(std::uint64_t) &&
                (std::is_integral_v<T> || std::is_pointer_v<T> || std::is_enum_v<T>)) {
    asm volatile("" : : "r"(value) : "memory");
  } else {
    asm volatile("" : : "m"(value) : "memory");
  }
}

[[gnu::always_inline]] inline void clobber_memory() noexcept { asm volatile("" : : : "memory"); }

template <typename Fn>
[[nodiscard]] std::uint64_t measure_cycles10(std::uint32_t warmup, std::uint32_t iters,
                                             Fn&& fn) noexcept {
  for (std::uint32_t i = 0; i < warmup; ++i) {
    fn();
  }

  constexpr std::size_t TRIALS = 5;
  std::array<std::uint64_t, TRIALS> samples{};
  for (std::size_t t = 0; t < TRIALS; ++t) {
    std::uint64_t start = rdtsc_ordered();
    for (std::uint32_t i = 0; i < iters; ++i) {
      fn();
    }
    std::uint64_t end = rdtsc_ordered();
    samples[t] = end >= start ? (end - start) : 0;
  }

  std::ranges::sort(samples);
  std::uint64_t median = samples[TRIALS / 2];
  return (median * 10 + iters / 2) / iters;
}

template <typename Fn>
std::uint64_t report(const char* name, std::uint32_t warmup, std::uint32_t iters,
                     Fn&& fn) noexcept {
  std::uint64_t cyc10 = measure_cycles10(warmup, iters, static_cast<Fn&&>(fn));
  detail::print("bench {:<40} {}.{} cyc/op ({} iters)\n", name, cyc10 / 10, cyc10 % 10, iters);
  return cyc10;
}
}  // namespace ktest::bench
