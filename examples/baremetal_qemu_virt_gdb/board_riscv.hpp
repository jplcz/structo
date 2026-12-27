// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board_riscv.hpp
 * @brief What the GDB test kernel needs of a RISC-V virt board in M-mode: the NS16550 that GDB is connected to, which
 * the kernel polls, and interrupts between harts through the CLINT.
 */

#include "platform.hpp"

#include <structo/debug/gdb_arch.hpp>

#include <reloco/optional.hpp>

#include <cstdint>

namespace board {

using arch = structo::debug::gdb_riscv<std::uintptr_t>;
using frame = arch::frame_type;
inline constexpr bool port_interrupts = false;
struct hardware {}; ///< RISC-V has trigger registers; this kernel does without.

inline reloco::optional<std::uint8_t> uart_get() noexcept {
  if ((platform::uart_reg(platform::uart_lsr) & 1) == 0)
    return reloco::nullopt;
  return static_cast<std::uint8_t>(platform::uart_reg(platform::uart_thr));
}
inline void uart_put(std::uint8_t c) noexcept {
  while ((platform::uart_reg(platform::uart_lsr) & platform::lsr_thre) == 0) {
  }
  platform::uart_reg(platform::uart_thr) = c;
}
inline volatile std::uint32_t &software_interrupt(unsigned hart) noexcept {
  return *reinterpret_cast<volatile std::uint32_t *>(0x0200'0000 + 4 * std::uintptr_t{hart});
}
inline unsigned current_cpu() noexcept {
  unsigned long v;
  asm volatile("csrr %0, mhartid" : "=r"(v));
  return static_cast<unsigned>(v);
}
inline bool begin_cpu(unsigned cpu) noexcept {
  software_interrupt(cpu) = 0;
  asm volatile("fence rw, rw; csrsi mie, 8; csrsi mstatus, 8" ::: "memory");
  return true;
}
inline void mask_interrupts(bool on) noexcept {
  using structo::arch::riscv::irq::privilege;
  if (on)
    platform::disable_interrupts<privilege::machine>();
  else
    asm volatile("csrsi mstatus, 8" ::: "memory");
}
inline void start_second_cpu() noexcept { software_interrupt(1) = 1; }
inline void stop_cpus() noexcept { software_interrupt(1 - current_cpu()) = 1; }
inline void code_written(std::uintptr_t, std::size_t) noexcept {
  asm volatile("fence.i" ::: "memory"); // The other hart does its own when it goes on: see trap().
}

enum class event : std::uint8_t { exception, stop, port, nothing };
inline event what(unsigned long kind) noexcept {
  constexpr unsigned long interrupt = ~(~0ul >> 1);
  if ((kind & interrupt) == 0)
    return event::exception;
  if (kind != (interrupt | 3))
    return event::nothing;
  software_interrupt(current_cpu()) = 0;
  return event::stop;
}
inline reloco::optional<structo::debug::stop_reason> reason(unsigned long kind) noexcept {
  std::uintptr_t value;
  asm volatile("csrr %0, mtval" : "=r"(value));
  return arch::decode(kind, value);
}
inline constexpr std::uintptr_t nowhere = 0x0100'0000; ///< No memory there.
/** @brief Restarts the machine; its memory stays as it is. */
[[noreturn]] inline void reset() noexcept {
  asm volatile("fence rw, rw" ::: "memory");
  *reinterpret_cast<volatile std::uint32_t *>(0x10'0000) = 0x7777; // the test device's reset
  for (;;) {
  }
}
inline void breakpoint() noexcept { asm volatile("ebreak"); }

/** @brief Adds with a load-reserved and store-conditional pair, which a debugger must not take apart. */
[[gnu::noinline]] inline void atomic_add(volatile std::uint32_t *to, std::uint32_t n) noexcept {
  std::uint32_t v, failed;
  asm volatile("1: lr.w %0, (%2); add %0, %0, %3; sc.w %1, %0, (%2); bnez %1, 1b"
               : "=&r"(v), "=&r"(failed)
               : "r"(to), "r"(n)
               : "memory");
}

} // namespace board
