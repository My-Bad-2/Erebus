#pragma once

#include <erebus/abi.hpp>

#include "core/cap.hpp"
#include "core/errors.hpp"

namespace kernel::core::ipc {
using ::erebus::abi::IpcBuffer;
using ::erebus::abi::Message;
using ::erebus::abi::MsgFlags;
using ::erebus::abi::MsgTag;
using CapTransferItem = ::erebus::abi::CapTransfer;

[[nodiscard]] constexpr bool has_msg_flag(MsgFlags flags, MsgFlags test) noexcept {
  return erebus::has_all_flags(flags, test);
}
}  // namespace kernel::core::ipc
