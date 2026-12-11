#pragma once

#include <cstdint>

#include "limine.h"

namespace kernel::boot {
inline constexpr std::uint64_t BASE_REVISION = 6;

extern volatile limine_rsdp_request rsdp_request;
extern volatile limine_hhdm_request hhdm_request;
extern volatile limine_memmap_request memmap_request;
extern volatile limine_mp_request mp_request;
extern volatile limine_executable_address_request executable_address_request;
extern volatile limine_executable_file_request executable_file_request;
extern volatile limine_module_request module_request;
extern volatile limine_framebuffer_request framebuffer_request;

void validate() noexcept;
}  // namespace kernel::boot
