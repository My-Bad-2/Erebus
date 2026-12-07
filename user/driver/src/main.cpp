#include "sys/syscalls.hpp"

namespace user {
int main() {
  sys::debug::print("Hello, World!\n");
  return 0;
}
}