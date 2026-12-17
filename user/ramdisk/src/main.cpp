#include <span>

#include "blk_server/server.hpp"
#include "ramdisk/backend.hpp"
#include "rt/log.hpp"

namespace user {
int main() noexcept {
  rt::log::set_tag("ramdisk");

  auto disk = ramdisk::RamDiskBackend::create("ram0", 512, 2048);
  if (!disk) {
    rt::log::error("failed to create backing VMO: {}", sys::to_string(disk.error()));
    return 1;
  }

  rt::log::info("online (ram0, 1 MiB)");
  blk_server::BlockBackend* backend = &*disk;
  return blk_server::serve_driver(std::span{&backend, 1});
}
}  // namespace user
