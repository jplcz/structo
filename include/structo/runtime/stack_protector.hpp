// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file runtime/stack_protector.hpp
 * @brief The `__stack_chk_guard` canary and `__stack_chk_fail` handler that code built with `-fstack-protector*`
 * needs, for kernels and firmware without a C library to provide them.
 *
 * With `-fstack-protector-strong` (or `-all`), the compiler copies a guard value onto the stack in each protected
 * function's prologue and compares it before returning; a mismatch means a buffer overflow overwrote the return
 * path, and the function calls `__stack_chk_fail()` instead of returning. Hosted programs get both symbols from
 * the C library. This header provides them for everyone else.
 *
 * ## Setup
 *
 * Put the definitions in exactly one `.cpp` file, and randomize the guard as early as possible:
 * @code
 * #include <structo/runtime/stack_protector.hpp>
 *
 * struct kernel_stack_traits {
 *   // Required. Called in the function whose canary was overwritten; its stack can no longer be trusted, so
 *   // report from a known-good stack if possible and stop.
 *   [[noreturn]] static void stack_smashed(std::uintptr_t return_address) noexcept {
 *     early_console_printf("stack smashing detected near %p\n", return_address);
 *     halt_all_cpus();
 *   }
 * };
 *
 * STRUCTO_STACK_PROTECTOR_RUNTIME(kernel_stack_traits)
 *
 * // The first C++ function to run. It must not be stack-protected (or never return), because changing the
 * // guard invalidates the canaries of every frame already on the stack.
 * extern "C" STRUCTO_NO_STACK_PROTECTOR [[noreturn]] void kernel_entry() {
 *   structo::rt::set_stack_guard(structo::rt::stack_guard_from_entropy(hw_random_u64() ^ read_cycle_counter()));
 *   kernel_main(); // stack-protected from here on
 * }
 * @endcode
 *
 * Until `set_stack_guard` runs, the guard holds `STRUCTO_STACK_GUARD_INITIAL` (overridable), which still catches
 * accidental overflows but not deliberate ones.
 *
 * ## Compiler flags
 *
 * Code must read the guard from the global `__stack_chk_guard`: that is the default on 32- and 64-bit Arm and
 * RISC-V. On x86 the default is a thread-local slot (`%fs:0x28`/`%gs:0x14`), so build with
 * `-mstack-protector-guard=global` (GCC 8+, Clang 14+) or set up that slot yourself. Per-CPU or per-task guards
 * (`-mstack-protector-guard=sysreg`/`-mstack-protector-guard-reg=`) do not use `__stack_chk_guard`; only
 * `__stack_chk_fail` from this header applies to them.
 */

#include <cstdint>
#include <reloco/lifetime.hpp>

#if defined(__has_attribute)
#if __has_attribute(no_stack_protector)
#define STRUCTO_NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#endif
#endif
#if !defined(STRUCTO_NO_STACK_PROTECTOR)
#if defined(__GNUC__) && !defined(__clang__)
#define STRUCTO_NO_STACK_PROTECTOR __attribute__((optimize("no-stack-protector")))
#else
/** @brief Marks a function as not stack-protected (empty where the compiler has no such attribute). */
#define STRUCTO_NO_STACK_PROTECTOR
#endif
#endif

/**
 * @brief The guard value before `set_stack_guard` runs. Its lowest-addressed byte is zero on little-endian
 * targets, so string functions cannot copy the guard past a terminator.
 */
#ifndef STRUCTO_STACK_GUARD_INITIAL
#define STRUCTO_STACK_GUARD_INITIAL 0x595e9fbd94fda700ULL
#endif

/** @brief The stack canary every protected function compares against; defined by `STRUCTO_STACK_PROTECTOR_RUNTIME`. */
extern "C" std::uintptr_t __stack_chk_guard; // NOLINT(bugprone-reserved-identifier): the compiler's ABI name.

namespace structo::rt {

/**
 * @brief A guard value from @p entropy (hardware random bits, a cycle counter, a boot nonce): mixed so that weak
 * entropy is spread over every bit, then with its lowest-addressed byte cleared (glibc's convention: a string
 * overflow cannot write the guard back, because copying stops at the zero byte). Never zero.
 */
[[nodiscard]] constexpr std::uintptr_t stack_guard_from_entropy(std::uint64_t entropy) noexcept {
  // splitmix64 finalizer
  std::uint64_t z = entropy + 0x9e3779b97f4a7c15ULL;
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  z ^= z >> 31;
  if constexpr (sizeof(std::uintptr_t) < sizeof(std::uint64_t)) {
    z ^= z >> 32;
  }
  auto guard = static_cast<std::uintptr_t>(z);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  guard &= ~(static_cast<std::uintptr_t>(0xFF) << ((sizeof(std::uintptr_t) - 1) * 8));
#else
  guard &= ~static_cast<std::uintptr_t>(0xFF);
#endif
  return guard != 0 ? guard : static_cast<std::uintptr_t>(STRUCTO_STACK_GUARD_INITIAL);
}

/**
 * @brief Installs @p guard as the stack canary. Call it once, early, from a function that is not stack-protected
 * or never returns: every protected frame already on the stack holds the old value and would fail its check.
 * Unsafe, as Rust's `static mut` write: the canary is a compiler-ABI global every protected frame reads.
 */
RELOCO_UNSAFE("no stack-protected frame is live, and no other thread runs code that reads the canary meanwhile")
STRUCTO_NO_STACK_PROTECTOR inline void set_stack_guard(std::uintptr_t guard) noexcept {
  RELOCO_UNSAFE("no stack-protected frame is live, and no other thread runs code that reads the canary meanwhile") {
    *static_cast<volatile std::uintptr_t *>(&__stack_chk_guard) = guard;
  }
}

} // namespace structo::rt

#if defined(__clang__) || defined(__GNUC__)

#define STRUCTO_DETAIL_STACK_PROTECTOR_ENTRY RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")

/**
 * @brief Defines `__stack_chk_guard` (initially `STRUCTO_STACK_GUARD_INITIAL`), `__stack_chk_fail` and
 * `__stack_chk_fail_local` (used by 32-bit x86 position-independent code), the latter two calling
 * `Traits::stack_smashed(return_address)`. Expand once, at namespace scope, in one translation unit.
 */
#define STRUCTO_STACK_PROTECTOR_RUNTIME(Traits)                                                                        \
  extern "C" {                                                                                                         \
  RELOCO_UNSAFE_ATTR("a compiler ABI symbol, defined once in the image")                                               \
  __attribute__((used)) ::std::uintptr_t __stack_chk_guard =                                                           \
      static_cast<::std::uintptr_t>(STRUCTO_STACK_GUARD_INITIAL);                                                      \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_STACK_PROTECTOR_ENTRY                                                         \
      __attribute__((used, noinline)) STRUCTO_NO_STACK_PROTECTOR void                                                  \
      __stack_chk_fail(void) {                                                                                         \
    Traits::stack_smashed(reinterpret_cast<::std::uintptr_t>(__builtin_return_address(0)));                            \
    __builtin_trap();                                                                                                  \
  }                                                                                                                    \
  extern "C" [[noreturn]] STRUCTO_DETAIL_STACK_PROTECTOR_ENTRY                                                         \
      __attribute__((used, noinline, visibility("hidden"))) STRUCTO_NO_STACK_PROTECTOR void                            \
      __stack_chk_fail_local(void) {                                                                                   \
    Traits::stack_smashed(reinterpret_cast<::std::uintptr_t>(__builtin_return_address(0)));                            \
    __builtin_trap();                                                                                                  \
  }

#else
#define STRUCTO_STACK_PROTECTOR_RUNTIME(Traits)
#endif
