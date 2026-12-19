#pragma once

#include <containers/vector.hpp>
#include <cstdint>

#include "pci/caps.hpp"
#include "pci/ecam.hpp"
#include "pci/regs.hpp"
#include "sys/errors.hpp"

namespace user::pci {
// Enables `num_vfs` Virtual Functions on an SR-IOV Physical Function (0 disables all VFs) and
// writes the resulting VF BDFs into `out_vf_bdfs`.
[[nodiscard]] sys::Result<void> configure_sriov(const EcamSpace& ecam, Bdf pf_bdf,
                                                const DeviceCapabilities& caps,
                                                std::uint16_t num_vfs,
                                                ulib::Vector<Bdf>& out_vf_bdfs) noexcept;
}  // namespace user::pci