// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board.hpp
 * @brief Where QEMU has the TPM, and a clock.
 */

#include "platform.hpp"
#include "traps.hpp"

#include <atomic>
#include <cstdint>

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
