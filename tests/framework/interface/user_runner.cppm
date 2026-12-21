export module erebus.ktest.user;

export import erebus.ktest;

export namespace ktest {
[[nodiscard]] int run_all() noexcept;
}  // namespace ktest

export namespace user::testing {
using ::ktest::cpu_count;
using ::ktest::Rng;
using ::ktest::sync_cpus;
}  // namespace user::testing
