#pragma once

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
