// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board.hpp
 * @brief The flash of QEMU's virt boards (Arm and RISC-V, 32 and 64 bits) and of its PC, a clock, and restarts.
 */

#include "platform.hpp"

#include <structo/hw/cfi_flash.hpp>
#include <structo/io_space_ref.hpp>
#include <structo/mmio_space.hpp>

#include <cstdint>

namespace board {

#if defined(__x86_64__) || defined(__i386__)
inline std::uint64_t now_ms() noexcept {
  std::uint32_t low, high;
  asm volatile("rdtsc" : "=a"(low), "=d"(high));
  return ((std::uint64_t{high} << 32) | low) >> 20; // 1 GHz on QEMU's emulated CPUs
}
inline constexpr std::uintptr_t flash_base = 0xFFDC'0000; // 2 MiB before the 256 KiB of the BIOS
inline constexpr std::size_t flash_size = 0x20'0000;
inline constexpr unsigned flash_bus = 1;
inline constexpr std::uintptr_t program_base = 0x0200'0000;
[[noreturn]] inline void reset() noexcept { platform::reset(); }

#elif defined(__riscv)
inline std::uint64_t now_ms() noexcept { return platform::counter() / platform::ticks_per_ms; }
inline constexpr std::uintptr_t flash_base = 0x2200'0000; // the second of two
inline constexpr std::size_t flash_size = 0x200'0000;
inline constexpr unsigned flash_bus = 4;
inline constexpr std::uintptr_t program_base = 0x8200'0000;
[[noreturn]] inline void reset() noexcept {
  asm volatile("fence rw, rw" ::: "memory");
  *reinterpret_cast<volatile std::uint32_t *>(0x10'0000) = 0x7777; // the test device's reset
  for (;;) {
  }
}

#else
inline std::uint64_t now_ms() noexcept { return platform::counter() / (platform::frequency() / 1000); }
inline constexpr std::uintptr_t flash_base = 0x0400'0000; // the second of two
inline constexpr std::size_t flash_size = 0x400'0000;
inline constexpr unsigned flash_bus = 4;
inline constexpr std::uintptr_t program_base = 0x4200'0000;
[[noreturn]] inline void reset() noexcept {
#if defined(__aarch64__)
  register std::uint64_t function asm("x0") = 0x8400'0009; // PSCI SYSTEM_RESET
  asm volatile("dsb sy; hvc #0" : "+r"(function)::"memory");
#else
  register std::uint32_t function asm("r0") = 0x8400'0009;
  asm volatile(".arch_extension virt\ndsb sy; hvc #0" : "+r"(function)::"memory");
#endif
  for (;;) {
  }
}
#endif

struct env {
  std::uint64_t now_ms() const noexcept { return board::now_ms(); }
  void relax() const noexcept {}
};
using flash = structo::hw::cfi_flash<env>;

/** @brief The registers of the flash. */
inline structo::mmio_space_backend flash_window() noexcept {
  return structo::mmio_space_backend(reinterpret_cast<volatile void *>(flash_base), flash_size);
}

} // namespace board
