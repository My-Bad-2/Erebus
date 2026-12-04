#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <type_traits>

#include "core/errors.hpp"
#include "hal/smp/cpu_info.hpp"

#define SC_CONCAT_INNER(a, b) a##b
#define SC_CONCAT(a, b) SC_CONCAT_INNER(a, b)

#define SC_TRAMPOLINE(name) "__static_call_tramp_" #name

// One aligned 8-byte store rewrites a trampoline, so it must not cross 8 bytes. The section is
// named like a C identifier because lld never folds those, and --icf would merge trampolines.
// clang-format off
#define SC_TRAMPOLINE_BEGIN(name)                                               \
  ".pushsection static_call_tramps, \"ax\", @progbits\n\t"                      \
  ".balign 16, 0xcc\n\t"                                                        \
  ".globl " SC_TRAMPOLINE(name) "\n\t"                                          \
  ".hidden " SC_TRAMPOLINE(name) "\n\t"                                         \
  ".type " SC_TRAMPOLINE(name) ", @function\n"                                  \
  SC_TRAMPOLINE(name) ":\n\t"

#define SC_TRAMPOLINE_END(name)                                                 \
  ".size " SC_TRAMPOLINE(name) ", 8\n\t"                                        \
  ".popsection\n\t"

// `jmp rel32` to the operand, and `ret; nopl 0(%rax)`, each padded to 8 bytes with int3.
#define SC_JUMP_BYTES ".byte 0xe9\n\t.long %P0 - . - 4\n\t.byte 0xcc, 0xcc, 0xcc\n\t"
#define SC_RETURN_BYTES ".byte 0xc3, 0x0f, 0x1f, 0x40, 0x00, 0xcc, 0xcc, 0xcc\n\t"
// clang-format on

#define DECLARE_STATIC_CALL(ret_type, name, ...) \
  [[gnu::visibility("hidden")]] ret_type name(__VA_ARGS__) noexcept __asm__(SC_TRAMPOLINE(name))

#define DEFINE_STATIC_CALL(name, default_fn)                                                      \
  static_assert(std::same_as<decltype(&name), decltype(&default_fn)>,                             \
                "DEFINE_STATIC_CALL: " #default_fn " does not match the signature of " #name);    \
  [[gnu::used, gnu::noinline, gnu::no_instrument_function, gnu::section(".discard.static_call")]] \
  static void SC_CONCAT(__sc_def_, __COUNTER__)() noexcept {                                      \
    asm volatile(SC_TRAMPOLINE_BEGIN(name) SC_JUMP_BYTES SC_TRAMPOLINE_END(name)                  \
                 :                                                                                \
                 : "s"(&default_fn));                                                             \
  }

#define DEFINE_STATIC_CALL_NOP(name)                                   \
  static_assert(::kernel::patch::is_void_fn_ptr_v<decltype(&name)>,    \
                "DEFINE_STATIC_CALL_NOP: " #name " must return void"); \
  asm(SC_TRAMPOLINE_BEGIN(name) SC_RETURN_BYTES SC_TRAMPOLINE_END(name))

// The entries live in a section named like a C identifier for the same reason as the
// trampolines, and are kept by the linker script although nothing refers to them by name.
#define SC_TABLE_ENTRY(kind)                                                              \
  [[gnu::used, gnu::section("static_call_table")]] static constinit const auto SC_CONCAT( \
      kind, __COUNTER__)

#define REGISTER_STATIC_CALL_ALT_PRIO(name, alt_fn, prio, ...)                                   \
  static_assert(std::same_as<decltype(&name), decltype(&alt_fn)>,                                \
                "REGISTER_STATIC_CALL_ALT: " #alt_fn " does not match the signature of " #name); \
  SC_TABLE_ENTRY(__sc_alt_) = ::kernel::patch::make_static_call_entry(                           \
      &name, &alt_fn, prio, ::kernel::patch::make_feature_pack(__VA_ARGS__))

#define REGISTER_STATIC_CALL_ALT(name, alt_fn, ...) \
  REGISTER_STATIC_CALL_ALT_PRIO(name, alt_fn, 100, __VA_ARGS__)

#define DISABLE_STATIC_CALL_ON_FEATURE_PRIO(name, prio, ...)                            \
  static_assert(::kernel::patch::is_void_fn_ptr_v<decltype(&name)>,                     \
                "DISABLE_STATIC_CALL_ON_FEATURE: " #name " must return void");          \
  SC_TABLE_ENTRY(__sc_dis_) = ::kernel::patch::make_static_call_entry<decltype(&name)>( \
      &name, nullptr, prio, ::kernel::patch::make_feature_pack(__VA_ARGS__))

#define DISABLE_STATIC_CALL_ON_FEATURE(name, ...) \
  DISABLE_STATIC_CALL_ON_FEATURE_PRIO(name, 100, __VA_ARGS__)

namespace kernel::patch {
template <typename>
inline constexpr bool is_void_fn_ptr_v = false;

template <typename... Args>
inline constexpr bool is_void_fn_ptr_v<void (*)(Args...)> = true;

template <typename... Args>
inline constexpr bool is_void_fn_ptr_v<void (*)(Args...) noexcept> = true;

inline constexpr std::size_t MAX_FEATURE_REQUIREMENTS = 4;

struct FeatureReq {
  hw::Feature feature = hw::Feature::ALWAYS;
  bool negated = false;

  consteval FeatureReq() noexcept = default;
  consteval FeatureReq(const hw::Feature f) noexcept : feature{f} {}
  consteval FeatureReq(const hw::Feature f, const bool neg) noexcept : feature{f}, negated{neg} {}
};

struct FeaturePack {
  std::array<hw::Feature, MAX_FEATURE_REQUIREMENTS> list{};
  std::uint8_t count = 0;
  std::uint8_t negate_mask = 0;

  [[nodiscard]] constexpr bool is_met_by(const hw::CpuInfo& info) const noexcept {
    for (std::uint8_t i = 0; i < count; ++i) {
      const bool present = list[i] == hw::Feature::ALWAYS || info.has(list[i]);
      const bool must_be_absent = (negate_mask & (1u << i)) != 0;

      if (present == must_be_absent) {
        return false;
      }
    }

    return true;
  }
};

template <std::convertible_to<FeatureReq>... Reqs>
  requires(sizeof...(Reqs) >= 1 && sizeof...(Reqs) <= MAX_FEATURE_REQUIREMENTS)
[[nodiscard]] consteval FeaturePack make_feature_pack(const Reqs... reqs) noexcept {
  const std::array<FeatureReq, sizeof...(Reqs)> parsed{FeatureReq{reqs}...};
  FeaturePack pack{};
  pack.count = static_cast<std::uint8_t>(sizeof...(Reqs));

  for (std::size_t i = 0; i < parsed.size(); ++i) {
    pack.list[i] = parsed[i].feature;
    if (parsed[i].negated) {
      pack.negate_mask |= static_cast<std::uint8_t>(1u << i);
    }
  }

  return pack;
}

template <typename FnPtr>
struct TypedStaticCallEntry {
  FnPtr site;
  FnPtr target;
  FeaturePack requirements;
  std::uint16_t priority;
};

struct StaticCallEntry {
  std::uintptr_t site;
  std::uintptr_t target;
  FeaturePack requirements;
  std::uint16_t priority;
};

template <typename FnPtr>
[[nodiscard]] consteval TypedStaticCallEntry<FnPtr> make_static_call_entry(
    const FnPtr site, const FnPtr target, const std::uint16_t priority,
    const FeaturePack requirements) noexcept {
  static_assert(sizeof(FnPtr) == sizeof(std::uintptr_t));
  static_assert(sizeof(TypedStaticCallEntry<FnPtr>) == sizeof(StaticCallEntry) &&
                    alignof(TypedStaticCallEntry<FnPtr>) == alignof(StaticCallEntry),
                "the patcher would misread the static call table");
  return {.site = site, .target = target, .requirements = requirements, .priority = priority};
}

struct PatchOp {
  std::uintptr_t site;
  std::uintptr_t target;
};

template <typename FnPtr>
[[nodiscard]] constexpr PatchOp make_patch_op(const FnPtr site, const FnPtr target) noexcept {
  static_assert(std::is_pointer_v<FnPtr> && std::is_function_v<std::remove_pointer_t<FnPtr>>);
  return {.site = reinterpret_cast<std::uintptr_t>(site),
          .target = reinterpret_cast<std::uintptr_t>(target)};
}

template <typename VoidFnPtr>
  requires is_void_fn_ptr_v<VoidFnPtr>
[[nodiscard]] constexpr PatchOp make_nop_op(const VoidFnPtr site) noexcept {
  return {.site = reinterpret_cast<std::uintptr_t>(site), .target = 0};
}

class StaticCallPatcher {
 public:
  static std::expected<void, Error> apply_patches() noexcept;
  static std::expected<void, Error> patch(std::span<const PatchOp> ops) noexcept;

  template <typename FnPtr>
  static std::expected<void, Error> update(const FnPtr site, const FnPtr target) noexcept {
    const std::array ops{make_patch_op(site, target)};
    return patch(ops);
  }

  template <typename VoidFnPtr>
    requires is_void_fn_ptr_v<VoidFnPtr>
  static std::expected<void, Error> disable(const VoidFnPtr site) noexcept {
    const std::array ops{make_nop_op(site)};
    return patch(ops);
  }
};
}  // namespace kernel::patch

namespace kernel::hw {
[[nodiscard]] consteval patch::FeatureReq operator!(const Feature f) noexcept {
  return patch::FeatureReq{f, true};
}
}  // namespace kernel::hw
