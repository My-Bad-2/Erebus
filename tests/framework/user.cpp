module erebus.ktest.user;

import erebus.ktest;

namespace ktest {
int run_all() noexcept {
  detail::print("running {} tests\n", detail::registered_tests().size());

  Totals totals = detail::run_tests(detail::Order::Normal);
  totals += detail::run_tests(detail::Order::Last);
  totals += detail::run_tests(detail::Order::Destructive);

  detail::report(totals);
  return totals.failed == 0 ? 0 : 1;
}
}  // namespace ktest
