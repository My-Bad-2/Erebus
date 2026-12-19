# Shared libraries (`common/`)

Shared code lives under `common/` as seven independent subprojects with a strict dependency DAG so
one category cannot pull in or pollute another:

| Subproject | CMake target(s) | Depends on | Contents |
|---|---|---|---|
| `common/base/` | `erebus::base` (`INTERFACE`) | — | `internal/compiler.h`, `bit/*`, `math/maths.hpp`, `text/*`, `time/chrono.hpp` |
| `common/api/` | `erebus::api` (`INTERFACE`) | `erebus::base` | `erebus/abi.hpp`, `erebus/errors.hpp`, `erebus/pci_regs.hpp` |
| `common/simd/` | `erebus::simd` (`INTERFACE`) | `erebus::base` | `simd/simd.hpp`, `simd/isa.hpp`, `simd/arch_x86.hpp` |
| `common/libc/` | `erebus::klibc` / `erebus::ulibc` (`STATIC`) | `erebus::base`, `PRIVATE erebus::simd`, `erebus::cxx_headers` | ISO C headers, `<c*>` wrappers, `elf.h`, string/stdlib implementations |
| `common/containers/` | `erebus::containers` (`INTERFACE`) | `erebus::base` | `allocator.hpp`, `avl_tree.hpp`, `bplus_tree.hpp`, `hashmap.hpp`, `linked_list.hpp`, `lock_policy.hpp`, `ring_buffer.hpp`, `vector.hpp` |
| `common/crypto/` | `erebus::kcrypto` / `erebus::ucrypto` (`STATIC`) | `erebus::klibc` / `erebus::ulibc`, `PRIVATE erebus::simd` | `blake2b.hpp`, `chacha20.hpp`, `bytes.hpp` and implementations |
| `common/format/` | `erebus::format` (`INTERFACE`) | `erebus::base` | `kformat.hpp` (PCH), `format_string.hpp`, `formatters.hpp`, `string_buffer.hpp`, `fixed_point.hpp`, `log.hpp` |

A kernel can't use the host's C library: there's no operating system underneath it to call.
`common/libc` and `common/crypto` are each built twice—for `erebus::kernel_abi` (`klibc`/`kcrypto`)
and `erebus::user_abi` (`ulibc`/`ucrypto`, with `KLIB_USER` and `KLIB_THREAD_LOCAL_STRTOK`). All
`common/` targets mark their headers `SYSTEM`. `common/libc` links `erebus::cxx_headers` after its
own `include/` so `#include_next <cstdlib>` chains to `freestanding-cxx-hdrs-gnu`.
`common/base/include/internal/compiler.h` defines `KLIB_NAMESPACE` as `klib` for kernel builds and
`ulib` when `KLIB_USER` is defined, while `C_BEGIN_DECLS`/`C_END_DECLS` keep standard C library
symbols at global `extern "C"` linkage. Shared tests in `tests/klib/` are compiled into both
`kernel_test` and `user_test` and run in QEMU via `ninja -C build check` (there are no host-side
unit tests).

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

`common/libc/include/` exposes both ISO C headers (`string.h`, `stdlib.h`, `ctype.h`,
`inttypes.h`, `assert.h`) with global `extern "C"` linkage and C++ wrapper headers (`<cstring>`,
`<cstdlib>`, `<cctype>`, `<cinttypes>`, `<cassert>`) that import the standard functions into
`namespace std` (including `const`-correct `std::memchr`/`std::strchr`/`std::strrchr`/`std::strpbrk`/
`std::strstr` and `std::abs`/`std::div` overloads). C++ code includes `<cstring>`, `<cstdlib>`,
`<cctype>`, `<cinttypes>`, or `<cassert>` and calls `std::memset`, `std::strtol`, etc. directly
without a `klib::`/`ulib::` prefix. POSIX extensions (`strnlen`, `strtok_r`) stay at global scope
(`::strnlen`, `::strtok_r`). `<cstdlib>` uses `#include_next <cstdlib>` to chain into
`freestanding-cxx-hdrs-gnu`'s freestanding `abort`/`atexit`/`exit`.

Implementation notes:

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

## Shared containers, crypto, math, SIMD, and ELF definitions

Headers under `common/` are split into isolated subprojects under `KLIB_NAMESPACE` (`klib::` in the
kernel, `ulib::` in user space):

- `common/containers/` (`erebus::containers`): `allocator.hpp`, `avl_tree.hpp`, `bplus_tree.hpp`,
  `hashmap.hpp`, `linked_list.hpp`, `lock_policy.hpp`, `ring_buffer.hpp`, `vector.hpp`. See
  [data-structures.md](data-structures.md).
- `common/crypto/` (`erebus::kcrypto` / `erebus::ucrypto`): `blake2b.hpp`, `chacha20.hpp`,
  `bytes.hpp` (portable BLAKE2b, ChaCha20, `ChaChaRng`, `secure_zero()`, `equal_constant_time()`).
  `chacha20.cpp` dispatches through `common/simd` (`simd::dispatch<16>` / `Simd<16>` helpers)
  when 128-bit SIMD is enabled (`ucrypto`) and uses the GPR fallback in `-mgeneral-regs-only`
  `kcrypto` builds.
- `common/base/` (`erebus::base`): `internal/compiler.h`, `bit/{bitfield,bitmask,bmi_word,endian}.hpp`,
  `math/maths.hpp` (overflow-checked arithmetic, alignment, power-of-two helpers),
  `text/{kstring,string_util}.hpp`, and `time/chrono.hpp`.
- `common/simd/` (`erebus::simd`): `simd/{simd,isa,arch_x86}.hpp` (`isa::kTuning`, `dispatch<Width>`,
  SWAR/BMI helpers, `sfence()`, `Simd<N>` / `NativeSimd`).
- `common/format/` (`erebus::format`): `format/{kformat,format_string,formatters,string_buffer,fixed_point,log}.hpp`.
- `common/libc/include/elf.h`: ELF64 structures and constants shared by `kernel/src/proc/elf.cpp`
  and `user/libs/libproc/src/elf.cpp`.

## Where to find it

| Path | What's in it |
|---|---|
| `common/api/include/erebus/` | `abi.hpp`, `errors.hpp`, `pci_regs.hpp` (`erebus::api`) |
| `common/base/include/` | `internal/compiler.h`, `bit/*`, `math/maths.hpp`, `text/*`, `time/chrono.hpp` |
| `common/libc/include/` | `cstring`, `cstdlib`, `cctype`, `cinttypes`, `cassert`, `*.h`, `elf.h` |
| `common/containers/include/containers/` | `avl_tree.hpp`, `linked_list.hpp`, `ring_buffer.hpp`, `vector.hpp`, `bplus_tree.hpp`, `hashmap.hpp`, `allocator.hpp`, `lock_policy.hpp` |
| `common/crypto/include/crypto/` | `blake2b.hpp`, `chacha20.hpp`, `bytes.hpp` |
| `common/format/include/format/` | `kformat.hpp`, `format_string.hpp`, `formatters.hpp`, `string_buffer.hpp`, `fixed_point.hpp`, `log.hpp` |
| `common/simd/include/simd/` | `simd.hpp`, `isa.hpp`, `arch_x86.hpp` |
