<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Finding data races (`runtime/kcsan.hpp`)

A runtime for code compiled with `-fsanitize=thread`, for kernels and firmware. It works as Linux's KCSAN: of the loads
and stores that the compiler announces it picks one now and then, notes the address, and waits a little. If another CPU
or an interrupt touches the same bytes in that time, one of both writes, and not both are atomic, that is a data race:

```text
BUG: KCSAN: data-race at pc 0xffff800080012340 / pc 0xffff800080015678
write to 0xffff000001234560 of 4 bytes by 1 at pc 0xffff800080015678
read to 0xffff000001234560 of 4 bytes by 0 at pc 0xffff800080012340
value changed: 0x00000007 -> 0x00000008
```

Compared with ThreadSanitizer it needs no shadow memory, no C library, and no knowledge of the kernel's locks,
interrupts or threads. In exchange it finds only what happens while it looks: run the tests for a while, on several
CPUs. What it reports did happen.

```cpp
// kcsan.cpp, the one file without -fsanitize=thread
#include <structo/runtime/kcsan.hpp>

struct kernel_kcsan_traits {
  static structo::rt::kcsan_context &context() noexcept { return in_interrupt() ? this_cpu().kcsan : self().kcsan; }
  static void delay() noexcept { busy_wait_us(20); }
  static void report(const structo::rt::kcsan_report &r) noexcept { microfmt::format_to(console_sink(), "{}\n", r); }
  static bool enabled() noexcept { return kcsan_ready; }          // optional
  static std::uint64_t current() noexcept { return cpu_id(); }    // optional: the "by" of the reports
};
STRUCTO_KCSAN_RUNTIME(kernel_kcsan_traits)
```

| Compiler | Everything else |
|---|---|
| GCC | `-fsanitize=thread --param tsan-distinguish-volatile=1 --param tsan-instrument-func-entry-exit=0 -Wno-tsan` |
| Clang | `-fsanitize=thread -mllvm -tsan-distinguish-volatile=1 -mllvm -tsan-instrument-func-entry-exit=0 -mllvm -tsan-compound-read-before-write=1` |

It works on 32-bit and 64-bit Arm, RISC-V and x86. Clang's driver refuses `-fsanitize=thread` for 32-bit targets; write
`-Xclang -fsanitize=thread`. Use one compiler for the runtime and the rest. `-fsanitize=kernel-address` (see
[KASAN](kasan.md)) cannot be combined with it: make two builds.

Leave without instrumentation what runs before `context()` works or implements it, and `memcpy`, `memmove` and `memset`.

## Races that are meant

C++ has no harmless data races. Where one is meant, a `std::atomic` with `memory_order_relaxed` says so and costs
nothing. For the rest there is

- `structo::rt::kcsan_ignore<Traits>`, for a scope: the reader of a sequence lock, say.
- `volatile`, which counts as atomic unless `Traits::volatile_is_atomic` is false.

## Promises

```cpp
using kcsan = structo::rt::kcsan_runtime<kernel_kcsan_traits>;
kcsan::assert_exclusive_writer(state_);  // I hold the lock, others may only read
kcsan::assert_exclusive_access(buffer_); // it was taken off the list, it is mine
```

These also find atomic accesses that break the promise, which are no data race and yet a bug.

## Tuning

- `Traits::watch_every` (default 4000) and the length of `delay()` decide how much is found and how slow all gets.
- `STRUCTO_KCSAN_WATCHPOINTS` (default 64) is how many places can be watched at a time; no fewer than CPUs.
- Each race is reported once, for a pair of places in the code; `Traits::multi_shot` changes that.
- "Race of unknown origin" means that the memory changed and nobody announced it: assembly, a file without
  instrumentation, or a device. `Traits::unknown_origin = false` turns that off.

Missing barriers are not found, nor what shares a `kcsan_context`, such as an interrupt handler and the thread it
interrupted if `context()` does not tell them apart.
