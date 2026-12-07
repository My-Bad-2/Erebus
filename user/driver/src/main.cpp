#include "sys/syscalls.hpp"

namespace user {
int main() noexcept {
  sys::debug::print("Hello, World!\n");
  return 0;
}
}  // namespace user