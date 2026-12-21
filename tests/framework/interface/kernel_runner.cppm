export module erebus.ktest.kernel;

import erebus.kernel;
export import erebus.ktest;

export namespace kernel::testing {
using ::ktest::cpu_count;
using ::ktest::Rng;
using ::ktest::sync_cpus;

using StartUserTests = proc::Process* (*)() noexcept;

void run_all(StartUserTests start_user_tests) noexcept;
void run_on_ap() noexcept;
}  // namespace kernel::testing
