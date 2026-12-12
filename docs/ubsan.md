<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# `structo::rt` UBSan runtime

`include/structo/runtime/ubsan.hpp`

A small UndefinedBehaviorSanitizer runtime for kernels, hypervisors and
firmware. Code built with `-fsanitize=undefined` calls `__ubsan_handle_*`
functions when a check fails; hosted programs get them from compiler-rt or
GCC's `libubsan`, which need a C library, threads and `stderr`. This header
decodes the same compiler-generated check records and hands each finding to a
`Traits` policy. `{}` on the report writes the familiar line:

```text
kernel/sched.cpp:12:7: runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in type 'int'
```

## Setup

Expand the macros in exactly one `.cpp` file, compiled **without**
`-fsanitize=undefined` so that a fault while reporting cannot recurse:

```cpp
#include <structo/runtime/ubsan.hpp>

// Constant-initialized: usable before global constructors run.
structo::rt::ubsan_switch ubsan_reports;

struct kernel_ubsan_traits {
  // Optional. While false, recoverable checks are ignored; they are reported
  // the next time they fire after it turns true. Fatal ones skip report()
  // but still halt().
  static bool enabled() noexcept { return ubsan_reports.enabled(); }

  // Required. Called once per faulting source location.
  static void report(const structo::rt::ubsan_report &r) noexcept {
    microfmt::format_to(console_sink(), "{} (pc {:#x})\n", r, r.return_address);
  }

  // Optional. Called after report() for checks that must not continue:
  // `_abort` handlers (-fno-sanitize-recover), __builtin_unreachable, a
  // missing return. Defaults to __builtin_trap().
  [[noreturn]] static void halt(const structo::rt::ubsan_report &) noexcept { kernel_panic("UBSan"); }

  // Optional, for the vptr check: reject an address before the RTTI walk
  // reads it (a garbage vptr can point anywhere).
  static bool readable(std::uintptr_t address, std::size_t size) noexcept {
    return kernel_address_mapped(address, size);
  }
};

STRUCTO_UBSAN_RUNTIME(kernel_ubsan_traits)          // -fsanitize=undefined
STRUCTO_UBSAN_MINIMAL_RUNTIME(kernel_ubsan_traits)  // -fsanitize-minimal-runtime (Clang)
STRUCTO_UBSAN_VPTR_RUNTIME(kernel_ubsan_traits)     // -fsanitize=vptr (C++ with RTTI)

void console_init() { /* ... */ ubsan_reports.enable(); }
[[noreturn]] void kernel_panic(const char *why) { ubsan_reports.disable(); /* ... */ }
```

### Compiler flags

| Compiler | Instrumented code | Notes |
|---|---|---|
| Clang | `-fsanitize=undefined -fno-sanitize-link-runtime` | Includes the vptr check when RTTI is on: expand `STRUCTO_UBSAN_VPTR_RUNTIME` or add `-fno-sanitize=vptr` |
| GCC | `-fsanitize=undefined` | `-nostdlib` images do not link `libubsan`; add `-fsanitize=vptr` for the vptr check |
| Either | `-fno-sanitize-recover=<checks>` | Calls the `_abort` handlers: report, then `halt()` |
| Clang | `-fsanitize-minimal-runtime` | Argument-less handlers: the report has only the check and address |
| Clang | `-fsanitize-handler-preserve-all-regs` | Minimal `_preserve` handlers (x86-64, AArch64) |
| Either | `-fsanitize-trap=<checks>` | Traps inline; needs no runtime |

## Reports

`structo::rt::ubsan_report` carries:

| Member | Meaning |
|---|---|
| `check` | `ubsan_check`; `ubsan_check_name()` spells it as compiler-rt does (`add-overflow`) |
| `fatal` | `halt()` follows |
| `minimal` | From the minimal runtime: no location or values |
| `location` | File, line, column (for `nonnull_return`, the `return` statement) |
| `return_address` | Address in the instrumented code |

The formatter prints integers in decimal (128-bit values that do not fit in 64
bits as hex) and floating-point values as their raw bits, so no
floating-point formatting code is linked. Reports without a source location
(minimal runtime, `-fsanitize=local-bounds`) end in `at pc 0x...`.

Like compiler-rt, a recoverable check is reported once per source location:
the handler claims it by atomically overwriting the column in the
compiler-emitted record. The minimal runtime has no location to claim, so it
reports every time; filter in `report()` if that is too noisy.

## Checks

Integer overflow, division, shifts, array bounds (`bounds`, `local-bounds`),
null, misaligned and undersized pointer use, alignment assumptions (including
`assume_aligned` return values), pointer arithmetic overflow, unreachable code,
missing returns, VLA bounds, float-to-int casts, invalid `bool` and enum loads,
implicit conversions, `ctz`/`clz` of zero, `nonnull`/`_Nonnull` violations,
calls through a wrongly typed function pointer and, with
`STRUCTO_UBSAN_VPTR_RUNTIME`, the vptr check.

Not covered: CFI (`-fsanitize=cfi`, a separate sanitizer), Objective-C casts,
and the vptr check on the Microsoft C++ ABI or arm64e (pointer-authenticated
vtables).

## The vptr check

`-fsanitize=vptr` catches member calls, member accesses, downcasts and
`typeid`/`dynamic_cast` on an object whose dynamic type is wrong. The compiler
checks a hash of the object's vptr and the expected type against an inline
128-entry cache (`__ubsan_vptr_type_cache`) and calls the handler on a miss.
The handler then walks the Itanium C++ ABI RTTI: from the vtable's
offset-to-top and `type_info` through `__si_class_type_info` and
`__vmi_class_type_info` bases. If the object really contains the expected
type, it remembers the hash and returns quietly; otherwise it reports:

```text
drv.cpp:40:12: runtime error: downcast of address 0x... which does not point to an object of type 'Derived'; object is of type 'Base'
```

The walk is compiler-rt's, including its leniency for virtual bases. It reads
the RTTI structures directly, so the handler file itself needs neither RTTI nor
`dynamic_cast`. It refers to libsupc++'s or libc++abi's `type_info` vtables
through weak symbols, so it adds no link dependency. Type names are demangled
by microfmt's `itanium_demangler::format_type`, or printed raw when that
cannot parse them.

`STRUCTO_UBSAN_VPTR_SEEN_ENTRIES` (default 509, pointer-sized each) sizes the
set of already-verified hashes behind the inline cache; 0 disables it, and
every inline-cache miss walks the RTTI again.

## Testing

`ubsan_runtime<Traits>` exposes one static function per check, taking the
compiler's record, values, `fatal` and the return address, so handlers can be
driven directly with hand-built records. That is how `tests/test_ubsan_runtime.cpp` works, without
defining the `extern "C"` symbols in a binary that may itself run under a real
sanitizer. `tests/test_ubsan_runtime_integration.cpp` is instrumented and
linked against `tests/runtime/ubsan_handlers.cpp` instead of a sanitizer
runtime.

See also [stack_protector.md](stack_protector.md).
