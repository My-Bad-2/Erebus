module erebus.svc.root;

import erebus.rt;
import erebus.sys;
import std;

namespace user::root {
void run_fault_monitor(sys::CapId fault_endpoint) noexcept {
  rt::rpc::Server server{fault_endpoint};
  (void)server.run([](const rt::rpc::Request& req) noexcept -> rt::rpc::Reply {
    req.release_caps(0);

    std::uint64_t badge = req.badge();
    std::uint64_t rip = req.word(2);
    std::uint64_t tid = req.word(3);

    switch (static_cast<sys::FaultLabel>(req.label())) {
      case sys::FaultLabel::PageFault:
        rt::log::error("fault: child #{} (tid {}) #PF at {:#x} (access {:#x}, rip {:#x})", badge,
                       tid, req.word(0), req.word(1), rip);
        break;
      case sys::FaultLabel::UserException:
        rt::log::error("fault: child #{} (tid {}) exception {} (err {:#x}, rip {:#x})", badge, tid,
                       req.word(0), req.word(1), rip);
        break;
      case sys::FaultLabel::CapFault:
        rt::log::error("fault: child #{} (tid {}) cap fault {:#x} (err {:#x}, rip {:#x})", badge,
                       tid, req.word(0), req.word(1), rip);
        break;
      default:
        rt::log::error("fault: child #{} (tid {}) label {:#x} (rip {:#x})", badge, tid, req.label(),
                       rip);
        break;
    }

    // Returning an error tells the kernel to terminate the faulting process cleanly.
    return rt::rpc::Reply::error(sys::Error::PageFault);
  });
}
}  // namespace user::root
