<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# `structo::rt` stack protector runtime

`include/structo/runtime/stack_protector.hpp`

With `-fstack-protector-strong` (or `-all`), the compiler copies a guard value
into each protected function's frame and checks it before returning. A
mismatch means a buffer overflow overwrote the frame, and the function calls
`__stack_chk_fail()` instead of returning. Hosted programs get
`__stack_chk_guard` and `__stack_chk_fail` from the C library; this header
provides them for kernels and firmware.

## Setup

```cpp
#include <structo/runtime/stack_protector.hpp>

struct kernel_stack_traits {
  // Required. The faulting frame cannot be trusted: report from a known-good
  // stack if possible, and stop.
  [[noreturn]] static void stack_smashed(std::uintptr_t return_address) noexcept {
    early_console_printf("stack smashing detected near %p\n", return_address);
    halt_all_cpus();
  }
};

STRUCTO_STACK_PROTECTOR_RUNTIME(kernel_stack_traits) // in exactly one .cpp

// The first C++ code to run: not stack-protected, and never returns, because
// changing the guard invalidates the canary of every frame already on the stack.
extern "C" STRUCTO_NO_STACK_PROTECTOR [[noreturn]] void kernel_entry() {
  structo::rt::set_stack_guard(structo::rt::stack_guard_from_entropy(hw_random_u64() ^ read_cycle_counter()));
  kernel_main();
}
```

| Item | Purpose |
|---|---|
| `STRUCTO_STACK_PROTECTOR_RUNTIME(Traits)` | Defines `__stack_chk_guard`, `__stack_chk_fail` and `__stack_chk_fail_local` (32-bit x86 PIC) |
| `stack_guard_from_entropy(u64)` | Mixes entropy (splitmix64) and clears the guard's lowest-addressed byte, so string overflows cannot copy it; never 0; `constexpr` |
| `set_stack_guard(guard)` | Installs the guard; not itself stack-protected |
| `STRUCTO_NO_STACK_PROTECTOR` | `no_stack_protector`, or GCC's `optimize("no-stack-protector")` before GCC 11 |
| `STRUCTO_STACK_GUARD_INITIAL` | The guard until `set_stack_guard` runs; overridable |

## Compiler flags

Protected code must read the guard from the global `__stack_chk_guard`. That
is the default on 32- and 64-bit Arm and on RISC-V. On x86 the default is a
thread-local slot (`%fs:0x28`/`%gs:0x14`), so build with
`-mstack-protector-guard=global` (GCC 8+, Clang 14+) or set up that slot
yourself. With per-CPU or per-task guards
(`-mstack-protector-guard=sysreg`, `-mstack-protector-guard-reg=`), only
`__stack_chk_fail` from this header applies.

`tests/test_stack_protector_integration.cpp` overflows a real stack buffer
under `-fstack-protector-all -mstack-protector-guard=global` and checks that
the report arrives.

See also [ubsan.md](ubsan.md).
