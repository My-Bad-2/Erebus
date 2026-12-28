module erebus.kernel;

import :base;
import std;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :ipc_core;
import :ipc_objects;
import :pagemap_detail;
import :percpu;
import :pmm;
import :priv_syscall_handlers;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::syscall::handlers {
namespace {
using memory::vmm::AccessFlags;
using memory::vmm::has_flag;

constexpr AccessFlags PROTECTION = AccessFlags::Read | AccessFlags::Write | AccessFlags::Execute;

[[nodiscard]] constexpr bool violates_wx(AccessFlags access) noexcept {
  return has_flag(access, AccessFlags::Write | AccessFlags::Execute) ||
         has_flag(access, AccessFlags::Stack | AccessFlags::Execute);
}
}  // namespace

std::int64_t mem_allocate(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  auto size = size_arg(frame.arg<1>());
  auto access = access_arg(frame.arg<2>(), PROTECTION | AccessFlags::Populate | AccessFlags::Stack);
  auto page_size = page_size_arg(frame.arg<3>());
  auto hint = hint_arg(frame.arg<4>());

  Error error = first_error(proc_id, size, access, page_size, hint);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  if (violates_wx(*access)) [[unlikely]] {
    return encode_error(Error::SecurityViolation);
  }

  if (has_flag(*access, AccessFlags::Stack) && *page_size == memory::vmm::PageSize::Size1G)
      [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  if (proc_id->is_null()) [[likely]] {
    return to_rax(caller_space().and_then([&](memory::vmm::AddressSpace* space) {
      return space->alloc(*size, *access, memory::vmm::CacheMode::WriteBack, *page_size,
                          memory::vmm::VMAType::Anonymous, 0, *hint);
    }));
  }

  return to_rax(acquire_cap<ipc::ProcessCap>(*proc_id).and_then([&](const auto& process) {
    return process.object->allocate(process.rights, *size, *access, *page_size, *hint);
  }));
}

std::int64_t mem_protect(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  memory::VirtualAddress address = frame.address<1>();
  auto size = size_arg(frame.arg<2>());
  auto access = access_arg(frame.arg<3>(), PROTECTION);

  Error error = first_error(proc_id, size, access);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  if (violates_wx(*access)) [[unlikely]] {
    return encode_error(Error::SecurityViolation);
  }

  if (!hw::user::is_user_address(address) || !hw::user::is_user_range(address, *size))
      [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  if (proc_id->is_null()) [[likely]] {
    return to_rax(caller_space().and_then(
        [&](memory::vmm::AddressSpace* space) { return space->protect(address, *size, *access); }));
  }

  return to_rax(acquire_cap<ipc::ProcessCap>(*proc_id).and_then([&](const auto& process) {
    return process.object->protect(process.rights, address, *size, *access);
  }));
}

std::int64_t mem_unmap(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  if (!proc_id) [[unlikely]] {
    return encode_error(proc_id.error());
  }

  memory::VirtualAddress address = frame.address<1>();
  if (!hw::user::is_user_address(address)) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  if (proc_id->is_null()) [[likely]] {
    return to_rax(caller_space().and_then(
        [&](memory::vmm::AddressSpace* space) { return space->free(address); }));
  }

  return to_rax(acquire_cap<ipc::ProcessCap>(*proc_id).and_then(
      [&](const auto& process) { return process.object->unmap(process.rights, address); }));
}

std::int64_t mem_map_object(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  auto object = frame.cap_arg<1>();
  auto access = access_arg(frame.arg<2>(), PROTECTION);
  auto hint = hint_arg(frame.arg<5>());

  Error error = first_error(proc_id, object, access, hint);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  if (violates_wx(*access)) [[unlikely]] {
    return encode_error(Error::SecurityViolation);
  }

  std::size_t first_page = frame.arg<3>();
  std::size_t pages = frame.arg<4>();

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  if (proc_id->is_null()) [[likely]] {
    auto space = caller_space();
    if (!space) [[unlikely]] {
      return encode_error(space.error());
    }

    return to_rax((*cspace)->acquire<ipc::SharedVmObject>(*object).and_then([&](const auto& held) {
      return held.object->map_into(**space, held.rights, *access, first_page, pages, *hint);
    }));
  }

  return to_rax((*cspace)->acquire<ipc::ProcessCap>(*proc_id).and_then([&](const auto& process) {
    return process.object->map_shared(process.rights, **cspace, *object, *access, first_page, pages,
                                      *hint);
  }));
}

std::int64_t mem_derive_object(const Frame& frame) noexcept {
  auto obj_id = frame.cap_arg<0>();
  auto rights = rights_arg(frame.arg<3>());

  Error error = first_error(obj_id, rights);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  auto held = (*cspace)->acquire<ipc::SharedVmObject>(*obj_id);
  if (!held) [[unlikely]] {
    return encode_error(held.error());
  }

  auto slice = held->object->derive(held->rights, frame.arg<1>(), frame.arg<2>(), caller_quota());
  if (!slice) [[unlikely]] {
    return encode_error(slice.error());
  }

  // A part is a new object, so its capability is an original, with no more rights than the one
  // it was made from.
  return to_rax((*cspace)->insert(**slice, *rights & held->rights));
}

std::int64_t mem_resize_object(const Frame& frame) noexcept {
  auto obj_id = frame.cap_arg<0>();
  if (!obj_id) [[unlikely]] {
    return encode_error(obj_id.error());
  }

  return to_rax(acquire_cap<ipc::SharedVmObject>(*obj_id).and_then(
      [&](const auto& held) { return held.object->resize(held.rights, frame.arg<1>()); }));
}

std::int64_t mem_translate_object(const Frame& frame) noexcept {
  auto obj_id = frame.cap_arg<0>();
  if (!obj_id) [[unlikely]] {
    return encode_error(obj_id.error());
  }

  return to_rax(acquire_cap<ipc::SharedVmObject>(*obj_id).and_then(
      [&](const auto& held) { return held.object->translate(held.rights, frame.arg<1>()); }));
}

std::int64_t mem_unmap_object_range(const Frame& frame) noexcept {
  auto obj_id = frame.cap_arg<0>();
  if (!obj_id) [[unlikely]] {
    return encode_error(obj_id.error());
  }

  constexpr std::uint64_t ALLOWED = std::to_underlying(erebus::abi::VmoUnmapFlags::DiscardPages);
  std::uint64_t raw_flags = frame.arg<3>();
  if ((raw_flags & ~ALLOWED) != 0) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  bool discard = (raw_flags & std::to_underlying(erebus::abi::VmoUnmapFlags::DiscardPages)) != 0;
  return to_rax(acquire_cap<ipc::SharedVmObject>(*obj_id).and_then([&](const auto& held) {
    return held.object->unmap_range(held.rights, frame.arg<1>(), frame.arg<2>(), discard);
  }));
}

std::int64_t mem_info(const Frame& frame) noexcept {
  memory::pmm::MemoryInfo machine = memory::pmm::memory_info();
  MemoryInfo info{
      .total_bytes = machine.total_bytes(),
      .free_bytes = machine.free_bytes(),
      .quota_used = 0,
      .quota_limit = 0,
      .quota_available = 0,
  };

  if (const memory::Quota* quota = caller_quota()) {
    info.quota_used = quota->used();
    info.quota_limit = quota->limit();
    info.quota_available = ~0ul;

    for (const memory::Quota* level = quota; level != nullptr; level = level->parent()) {
      std::size_t used = level->used();
      info.quota_available =
          std::min(info.quota_available, used < level->limit() ? level->limit() - used : 0);
    }
  }

  return to_rax(copy_to_user(frame.address<0>(), info));
}
}  // namespace kernel::core::syscall::handlers
