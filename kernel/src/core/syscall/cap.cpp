module erebus.kernel;

import std;
import :base;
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
// Puts the original capability to a new object in cspace, which keeps the object alive from
// then on, with every right.
template <typename T>
[[nodiscard]] std::int64_t insert_new(ipc::CSpace& cspace,
                                      const std::expected<ipc::CapRef<T>, Error>& made) noexcept {
  if (!made) [[unlikely]] {
    return encode_error(made.error());
  }

  return to_rax(cspace.insert(**made, ipc::CapRights::All));
}

// The two CSpaces a call moves a capability between: arguments 0 and 2.
struct Pair {
  ipc::CapRef<ipc::CSpace> source;
  ipc::CapRef<ipc::CSpace> target;
};

[[nodiscard]] std::expected<Pair, Error> resolve_pair(const Frame& frame,
                                                      ipc::CapRights from_source) noexcept {
  auto own = caller_cspace();
  auto src_space_id = frame.cap_arg<0>();
  auto dst_space_id = frame.cap_arg<2>();

  Error err = first_error(own, src_space_id, dst_space_id);
  if (err != Error::Success) [[unlikely]] {
    return std::unexpected(err);
  }

  auto source = resolve_cspace(**own, *src_space_id, from_source);
  if (!source) [[unlikely]] {
    return std::unexpected(source.error());
  }

  auto target = resolve_cspace(**own, *dst_space_id, ipc::CapRights::Write);
  if (!target) [[unlikely]] {
    return std::unexpected(target.error());
  }

  return Pair{.source = std::move(*source), .target = std::move(*target)};
}

[[nodiscard]] std::expected<ipc::CapRef<ipc::CSpace>, Error> resolve_one(
    const Frame& frame, ipc::CapRights required) noexcept {
  auto space_id = frame.cap_arg<0>();
  if (!space_id) [[unlikely]] {
    return std::unexpected(space_id.error());
  }

  return caller_cspace().and_then(
      [&](ipc::CSpace* own) { return resolve_cspace(*own, *space_id, required); });
}
}  // namespace

std::int64_t cap_create(const Frame& frame) noexcept {
  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  if (frame.arg<0>() > 0xFF) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  memory::Quota* quota = caller_quota();
  switch (static_cast<ipc::CapType>(frame.arg<0>())) {
    case ipc::CapType::Endpoint:
      return insert_new(**cspace, ipc::Endpoint::create_charged(quota));
    case ipc::CapType::Notification:
      return insert_new(**cspace, ipc::Notification::create_charged(quota));
    case ipc::CapType::CSpace:
      return insert_new(**cspace, ipc::CSpace::create_charged(quota));
    case ipc::CapType::VmObject: {
      auto size = size_arg(frame.arg<1>());
      auto page_size = page_size_arg(frame.arg<2>());
      if (Error error = first_error(size, page_size); error != Error::Success) [[unlikely]] {
        return encode_error(error);
      }

      return insert_new(**cspace, ipc::SharedVmObject::create(*size, *page_size, quota));
    }
    default:
      // Interrupts, MMIO, DMA, the IOMMU, threads and processes can't be made from nothing: their
      // capabilities are only handed down.
      return encode_error(Error::InvalidArgument);
  }
}

std::int64_t cap_mint(const Frame& frame) noexcept {
  auto src_id = frame.cap_arg<1>();
  auto rights = rights_arg(frame.arg<3>());
  if (Error error = first_error(src_id, rights); error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  if ((frame.arg<5>() & ~std::to_underlying(ipc::CapFlags::Pinned)) != 0) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  auto pair = resolve_pair(frame, ipc::CapRights::Read);
  if (!pair) [[unlikely]] {
    return encode_error(pair.error());
  }

  return to_rax(pair->source->mint(*src_id, *pair->target, *rights, frame.arg<4>(),
                                   static_cast<ipc::CapFlags>(frame.arg<5>())));
}

std::int64_t cap_copy(const Frame& frame) noexcept {
  auto src_id = frame.cap_arg<1>();
  auto mask = rights_arg(frame.arg<3>());
  if (Error error = first_error(src_id, mask); error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto pair = resolve_pair(frame, ipc::CapRights::Read);
  if (!pair) [[unlikely]] {
    return encode_error(pair.error());
  }

  return to_rax(pair->source->copy(*src_id, *pair->target, *mask));
}

std::int64_t cap_move(const Frame& frame) noexcept {
  auto src_id = frame.cap_arg<1>();
  if (!src_id) [[unlikely]] {
    return encode_error(src_id.error());
  }

  auto pair = resolve_pair(frame, ipc::CapRights::Write);
  if (!pair) [[unlikely]] {
    return encode_error(pair.error());
  }

  return to_rax(pair->source->move(*src_id, *pair->target));
}

std::int64_t cap_delete(const Frame& frame) noexcept {
  auto target_id = frame.cap_arg<1>();
  if (!target_id) [[unlikely]] {
    return encode_error(target_id.error());
  }

  return to_rax(resolve_one(frame, ipc::CapRights::Write).and_then([&](const auto& cspace) {
    return cspace->remove(*target_id);
  }));
}

std::int64_t cap_revoke(const Frame& frame) noexcept {
  auto target_id = frame.cap_arg<1>();
  if (!target_id) [[unlikely]] {
    return encode_error(target_id.error());
  }

  return to_rax(resolve_one(frame, ipc::CapRights::Revoke).and_then([&](const auto& cspace) {
    return cspace->revoke(*target_id);
  }));
}
}  // namespace kernel::core::syscall::handlers
