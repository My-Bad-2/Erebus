module;

#include <macros/ktest.hpp>

module erebus.ktest.kernel;

import std;
import erebus.ktest;
import erebus.kernel;

// Private hooks implemented in tests/framework/kernel_platform.cpp (module erebus.ktest).
extern "C" void ktest_kernel_finish() noexcept;
extern "C" void ktest_kernel_run_on_ap() noexcept;

namespace kernel::testing {
namespace {
using ::ktest::Totals;
using ::ktest::detail::TestCase;

constexpr auto USER_TESTS_TIMEOUT = klib::Duration::seconds(120);
constexpr auto USER_TESTS_GRACE = klib::Duration::seconds(5);

// Ends QEMU when it has an isa-debug-exit device at the port: it exits with (code << 1) | 1.
// Elsewhere nothing listens there, and the write goes nowhere.
void report_to_emulator([[maybe_unused]] bool passed) noexcept {
#ifdef EREBUS_KTEST_EXIT_PORT
  hw::IoResource{hw::IoType::PMIO, EREBUS_KTEST_EXIT_PORT}.write<std::uint32_t>(0, passed ? 0 : 1);
#endif
}

constinit StartUserTests g_start_user_tests = nullptr;

void run_user_image(std::uint32_t) noexcept {
#if defined(EREBUS_USER_REQUIRES_AVX512)
  constexpr std::uint64_t required_xcr0 = hw::XCR0{}
                                              .with_x87()
                                              .with_sse()
                                              .with_avx()
                                              .with_opmask()
                                              .with_zmm_hi256()
                                              .with_hi16_zmm()
                                              .raw();
  if ((hw::fpu::state_mask() & required_xcr0) != required_xcr0) {
    KTEST_SKIP("user image requires XSAVE/AVX-512 state");
  }
#elif defined(EREBUS_USER_REQUIRES_AVX)
  constexpr std::uint64_t required_xcr0 = hw::XCR0{}.with_x87().with_sse().with_avx().raw();
  if ((hw::fpu::state_mask() & required_xcr0) != required_xcr0) {
    KTEST_SKIP("user image requires XSAVE/AVX state");
  }
#endif

  proc::Process* process = g_start_user_tests != nullptr ? g_start_user_tests() : nullptr;
  if (process == nullptr) {
    ::ktest::detail::fail(KTEST_HERE, "the boot modules have no user test image to run");
    return;
  }

  proc::ProcessId pid = process->pid();
  int status = 0;
  auto collected = proc::kernel_process()->wait_child_for(pid, USER_TESTS_TIMEOUT, &status);
  if (!collected && collected.error() == Error::Timeout) {
    ::ktest::detail::fail_with(KTEST_HERE, "it did not finish within {} s",
                               USER_TESTS_TIMEOUT.to_ms() / 1000);
    process->exit(proc::EXIT_FAULT);
    collected = proc::kernel_process()->wait_child_for(pid, USER_TESTS_GRACE, &status);
    if (!collected) {
      ::ktest::detail::fail_with(KTEST_HERE, "it did not end when told to either");
    }

    return;
  }

  if (!collected) {
    ::ktest::detail::fail_with(KTEST_HERE, "cannot wait for it: error {:#x}",
                               std::to_underlying(collected.error()));
    return;
  }

  // 1 is what the image says when a test of its own failed, and it has said which already.
  if (status != 0) {
    ::ktest::detail::fail_with(KTEST_HERE, "it exited with status {}", status);
  }
}

constexpr TestCase USER_IMAGE{
    .suite = "UserSpace",
    .name = "every_user_test_passes",
    .body = &run_user_image,
    .mode = ::ktest::detail::Mode::Bsp,
    .order = ::ktest::detail::Order::Normal,
};
}  // namespace

void run_all(StartUserTests start_user_tests) noexcept {
  ::ktest::detail::print("running {} tests on {} CPUs\n",
                         ::ktest::detail::registered_tests().size() + 1, hw::smp::online_cpus());

  g_start_user_tests = start_user_tests;
  Totals totals = ::ktest::detail::run_tests(::ktest::detail::Order::Normal);
  totals += ::ktest::detail::run_one(USER_IMAGE);
  totals += ::ktest::detail::run_tests(::ktest::detail::Order::Last);
  totals += ::ktest::detail::run_tests(::ktest::detail::Order::Destructive);

  ktest_kernel_finish();

  ::ktest::detail::report(totals);
  report_to_emulator(totals.failed == 0);
}

void run_on_ap() noexcept { ktest_kernel_run_on_ap(); }
}  // namespace kernel::testing
