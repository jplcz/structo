// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board.hpp
 * @brief Where QEMU has the TPM, a clock, and what the startup files call: a trap ends the test.
 */

#include "platform.hpp"

#include <atomic>
#include <cstdint>

extern "C" {
void second_main() {} // This test has one CPU.
#if defined(__aarch64__) || defined(__arm__)
void gic_test_interrupt(int) { platform::exit(3); }
void test_non_secure_main() {}
int raise(int) { platform::exit(5); } // libgcc: a division by zero
#elif defined(__riscv)
void test_fault(unsigned long cause, unsigned long at) {
  rt::print("  fault ");
  rt::print_hex(cause);
  rt::print(" at ");
  rt::print_hex(at);
  rt::print("\n");
  platform::exit(4);
}
#else
void trap(unsigned long, void *) { platform::exit(4); }
#endif
}

namespace board {

#if defined(__aarch64__) || defined(__arm__)
inline constexpr std::uintptr_t tpm = 0x0C00'0000; // the first device of the platform bus
inline std::uint64_t now_ms() noexcept { return platform::counter() / (platform::frequency() / 1000); }
#elif defined(__riscv)
inline constexpr std::uintptr_t tpm = 0x0400'0000;
inline std::uint64_t now_ms() noexcept { return platform::counter() / 10'000; }
#else
inline constexpr std::uintptr_t tpm = 0xFED4'0000; // as in every PC
inline std::uint64_t now_ms() noexcept {
  std::uint32_t low, high;
  asm volatile("rdtsc" : "=a"(low), "=d"(high));
  return (low | (std::uint64_t{high} << 32)) / 2'000'000; // about: good enough for a timeout
}
#endif

struct env {
  std::uint64_t now_ms() const noexcept { return board::now_ms(); }
  void barrier() const noexcept { std::atomic_thread_fence(std::memory_order_seq_cst); }
  void relax() const noexcept {}
};

} // namespace board
