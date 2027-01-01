export module erebus.sys:invoker;

import std;
export import erebus.sys.abi;

// Host shim replacing x86-64 `syscall` inline asm; real syscall dispatch lives in
// host_syscalls.cpp.
export namespace user::sys {
namespace detail {
template <typename T>
concept HasRawMethod = requires(const std::remove_cvref_t<T>& val) {
  { val.raw() } noexcept -> std::integral;
};
}  // namespace detail

template <typename T>
concept SyscallArg =
    (std::integral<std::remove_cvref_t<T>> || std::is_pointer_v<std::remove_cvref_t<T>> ||
     std::is_enum_v<std::remove_cvref_t<T>> ||
     std::same_as<std::remove_cvref_t<T>, std::nullptr_t> || detail::HasRawMethod<T>) &&
    (sizeof(std::remove_cvref_t<T>) <= sizeof(std::uintptr_t));

struct DualReturn {
  long rax{0};
  std::uint64_t rdi{0};
};

class SyscallInvoker {
 public:
  template <SyscallArg... Args>
    requires(sizeof...(Args) <= 6)
  [[nodiscard]] static long invoke_raw(Syscall, Args...) noexcept {
    return static_cast<long>(encode_error(Error::NotImplemented));
  }

  template <SyscallArg... Args>
    requires(sizeof...(Args) <= 6)
  [[nodiscard]] static DualReturn invoke_dual_raw(Syscall, Args...) noexcept {
    return DualReturn{static_cast<long>(encode_error(Error::NotImplemented)), 0};
  }
};
}  // namespace user::sys
