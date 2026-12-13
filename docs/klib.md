# klib

klib is the small C and C++ library the kernel and the user programs are built against. A kernel
can't use the host's C library: there's no operating system underneath it to call. So klib
provides the parts that make sense without one: memory and string functions, number parsing,
sorting, formatted printing, time types, and helpers for describing hardware registers.

It is built as two static libraries—`klib` for `erebus::kernel_abi` and `ulib` for
`erebus::user_abi` (defining `KLIB_USER` and `KLIB_THREAD_LOCAL_STRTOK`)—with its headers marked
`SYSTEM` so `memcpy()` and friends resolve to klib's implementations instead of a host C library.
`klib/include/internal/compiler.h` defines `KLIB_NAMESPACE` as `klib` for kernel builds and `ulib`
when `KLIB_USER` is defined, allowing shared headers and containers to live in one place without
symbol collisions across ABIs. Its tests in `tests/klib/` are compiled into both `kernel_test` and
`user_test` and run in QEMU via `ninja -C build check` (there are no host-side unit tests).

## Formatted printing

`kformat` is `std::format` for a kernel: same syntax, but it writes into a bounded buffer and never
allocates.

```cpp
char buf[64];
klib::kprint(buf, sizeof(buf), "{} pages at {:#x}", count, address);
```

Format strings are checked at compile time. A placeholder without an argument, or an argument
without a placeholder, or a stray brace is a compile error, never a garbled log line at run time.

The specifiers follow `std::format` where they overlap:

| Spec | Meaning |
|---|---|
| `<` `>` `^` | left, right, centre (strings default left, numbers right) |
| `+` `-` space | sign always, negatives only (default), space for non-negatives |
| `#` | base prefix (`0x`, `0b`, `0`) |
| `0` | pad with zeros after the sign and prefix |
| `x X b B o p` | hex, binary, octal, pointer |
| `.N` | minimum digits for integers (like printf), maximum length for strings |

Negative numbers keep their sign in every base: `{:x}` of -26 is `-1a`.

`kprint()` writes at most `size - 1` characters plus a terminator, and returns the length the full
output would have had, like `snprintf()`. A result of `size` or more means it was cut short.
`format_to()` writes into any sink that has `push(char)` and `append(std::string_view)`, emitting
contiguous literal spans in bulk (`StringBuffer` backs `append()`, `append_fill()`, and
`advance()` with `memcpy()`/`memset()`).

Beyond the basic types, it can print:

- byte spans, as a hex dump (`[de ad be ef]`),
- anything iterable, as `[a, b, c]`, with the spec applied to each element,
- enums, as their underlying value,
- any type with a `format_as()` found by argument-dependent lookup (takes precedence over built-in
  enum, byte-span, and iterable formatters),
- values in ANSI colours and styles (`klib::styled()`) and values with a runtime width
  (`klib::dyn()`), both marked `[[clang::lifetimebound]]`,
- integers that stand for fractions: `klib::fixed<1000>(uptime_ms)` prints 12345 as `12.345`
  without floating point, respecting sign specifiers (`+`, `-`, space).

To print your own type, specialize `klib::formatter<T>`. Types without one print
`[?unsupported?]`.

## Time

`klib::Duration` is a signed span of nanoseconds (about ±292 years), and `klib::TimePoint` a moment
in nanoseconds since boot. The difference of two time points is computed modulo 2^64 and read as
signed, so it stays right even across a wrap of the counter. Literals like `5_ms` and `2_s` come
from `using namespace klib::literals;`.

Arithmetic doesn't check for overflow. No realistic timeout comes near it.

## Describing hardware registers

Device registers are full of bit fields, and getting a shift or mask wrong is an easy bug. The
`bitfield.hpp` macros generate typed getters and setters for a register's fields, plus `with_*`
variants that return a changed copy, so a register value can be built in one expression:

```cpp
class Lcr {
  std::uint8_t m_data{};

 public:
  constexpr explicit Lcr(const std::uint8_t raw = 0) noexcept : m_data(raw) {}
  BF_RW(std::uint8_t, word_length, 0, 2)
  BF_BIT_RW(dlab, 7)
};

constexpr auto lcr = Lcr{}.with_word_length(3).without_dlab();
```

Every field is checked at compile time to fit. Setters mask the value to the field's width, so an
oversized value can't spill into its neighbours. `BF_BIT_W1C` covers status bits that the hardware
clears when you write 1 to them.

## Small allocators

`BmiWord` hands out up to 64 slots, one bit each, atomically and without a lock using standard
C++ bit utilities (`std::countr_zero()`, `std::popcount()`, `x & (x - 1)`), which compile to
`bsf`/`popcnt` on the `x86-64-v2` baseline and lower to `tzcnt`/`blsr` when built with BMI1. It can
take the lowest free slot or the lowest free run of slots. Operations that find no room return 64.

## The C library parts

`string.h`, `stdlib.h`, `ctype.h` and `assert.h` follow ISO C (using `KLIB_NOEXCEPT` in shared C/C++
headers rather than redefining `noexcept`), with a few notes:

- `memcpy()`, `memmove()`, and `memset()` use unrolled SSE2 loops up to 512 bytes when `__SSE2__`
  is enabled (`ulib` user builds) or unrolled 64-bit GPR loops up to 256 bytes in
  `-mgeneral-regs-only` kernel `klib` builds, falling back to `rep movsb`/`rep stosb` (and backward
  copies for overlapping `memmove()`) above those thresholds.
- `memchr()`, `memcmp()`, `strlen()`, `strchr()`, and `strcmp()` scan 16–64 bytes per iteration
  under `__SSE2__` (`ulib`) and use aligned 8-byte SWAR word scans in `klib` without crossing a
  page boundary past a match or terminator.
- `qsort()` is introsort, so O(n log n) in the worst case. It isn't stable.
- `bsearch()` gallops from the front first with overflow-safe bounds, so keys near the start take
  fewer comparisons.
- `atoi()` wraps on overflow instead of being undefined. `strtol()` clamps as ISO C specifies and
  handles C23 `0b`/`0B` binary prefixes when `base == 2`.
- `ctype.h` functions return `int`, handle `EOF`, and classify plain ASCII only (0x80–0xFF and
  out-of-range values return 0).
- `strtok()` uses `constinit thread_local` state in `ulib` (`KLIB_THREAD_LOCAL_STRTOK`) and a
  single static pointer in `klib`; always use `strtok_r()` in the kernel.
- `assert()` calls `__assert_fail`, which the kernel and user runtime define to halt or abort with
  the condition and its location. `NDEBUG` compiles the checks out.

## Shared containers, math, SIMD, and ELF definitions

Kernel-independent containers and helpers live in `klib/include/` under `KLIB_NAMESPACE` (`klib::`
in the kernel, `ulib::` in user space):

- `avl_tree.hpp`, `linked_list.hpp`, `ring_buffer.hpp`, `vector.hpp`: freestanding containers
  (`AvlTree`, `SList`, `MpscRingBuffer`, `MpmcRingBuffer`, `RingDeque`, `Vector`). See
  [data-structures.md](data-structures.md).
- `maths.hpp`: overflow-checked arithmetic (`checked_add`, `checked_mul`, `align_up_checked`),
  rounding alignment/division (`align_up`, `align_down`, `div_round_up`), and power-of-two helpers.
- `simd.hpp` (with `internal/detail/isa.hpp` and `internal/detail/arch_x86.hpp`): compile-time ISA
  tuning (`isa::kTuning`), SWAR/BMI helpers, non-temporal fences (`sfence`), and `Simd<N>` /
  `NativeSimd` (16/32/64-byte SSE2/AVX2/AVX-512 primitives including `broadcast_u32` and
  `expand_bits_u32`, falling back to `x86-64-v2`-safe paths when newer ISA extensions are absent).
- `elf.h`: ELF64 structures and constants shared by `kernel/src/proc/elf.cpp` and
  `user/libs/libproc/src/elf.cpp`.

## Where to find it

| File | What's in it |
|---|---|
| `klib/include/internal/compiler.h` | `KLIB_NAMESPACE` (`klib`/`ulib`) and `KLIB_NOEXCEPT` |
| `klib/include/avl_tree.hpp`, `linked_list.hpp`, `ring_buffer.hpp`, `vector.hpp` | shared freestanding containers |
| `klib/include/maths.hpp` | overflow-checked math and alignment |
| `klib/include/simd.hpp` | `Simd<N>`, `NativeSimd`, SWAR/BMI helpers, `sfence()` |
| `klib/include/elf.h` | shared ELF64 definitions |
| `klib/include/kformat.hpp` | `kprint()`, `format_to()` |
| `klib/include/kformat/formatters.hpp` | `klib::formatter<T>` and the built-in ones |
| `klib/include/chrono.hpp` | `Duration`, `TimePoint`, literals |
| `klib/include/bitfield.hpp` | register field macros |
| `klib/include/bmi_word.hpp` | 64-slot bit allocator |
| `klib/include/fixed_point.hpp` | printing fractions |
| `klib/include/string.h`, `stdlib.h`, `ctype.h`, `assert.h` | the C library parts |
