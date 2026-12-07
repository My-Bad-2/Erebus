#pragma once

#include <cstdint>
#include <utility>

#include "rt/rpc.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
inline void run_fault_monitor(const sys::CapId fault_endpoint) noexcept {
  rt::rpc::Server server{fault_endpoint};
  (void)server.run([](const rt::rpc::Request& req) -> rt::rpc::Reply {
    req.release_caps(0);

    const std::uint64_t badge = req.badge();
    const std::uint64_t rip = req.word(2);
    const std::uint64_t tid = req.word(3);

    switch (static_cast<sys::FaultLabel>(req.label())) {
      case sys::FaultLabel::PageFault:
        sys::debug::print("fault: child #{} (tid {}) #PF at {:#x} (access {:#x}, rip {:#x})\n",
                          badge, tid, req.word(0), req.word(1), rip);
        break;
      case sys::FaultLabel::UserException:
        sys::debug::print("fault: child #{} (tid {}) exception {} (err {:#x}, rip {:#x})\n", badge,
                          tid, req.word(0), req.word(1), rip);
        break;
      case sys::FaultLabel::CapFault:
        sys::debug::print("fault: child #{} (tid {}) cap fault {:#x} (err {:#x}, rip {:#x})\n",
                          badge, tid, req.word(0), req.word(1), rip);
        break;
      default:
        sys::debug::print("fault: child #{} (tid {}) label {:#x} (rip {:#x})\n", badge, tid,
                          req.label(), rip);
        break;
    }

    // Returning an error tells the kernel to terminate the faulting process cleanly.
    return rt::rpc::Reply::error(sys::Error::PageFault);
  });
}
}  // namespace user::root