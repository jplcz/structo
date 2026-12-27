// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board_x86.hpp
 * @brief What the test kernels need of a PC: the serial port, which is polled, interrupts between CPUs through the
 * local APIC, the second CPU, and the debug registers.
 */

#include "platform.hpp"

#include <structo/arch/x86/debug_regs.hpp>
#include <structo/debug/gdb_arch.hpp>

#include <reloco/optional.hpp>

#include <cstdint>
#include <type_traits>

namespace board {

using arch = std::conditional_t<sizeof(void *) == 8, structo::debug::gdb_x86_64, structo::debug::gdb_i386>;
using frame = arch::frame_type;
using hardware = structo::arch::x86::debug_registers;
inline constexpr bool port_interrupts = false;
inline constexpr std::uint32_t stop_vector = 0x40;

inline reloco::optional<std::uint8_t> uart_get() noexcept {
  if (!platform::uart_has_data())
    return reloco::nullopt;
  return platform::in8(platform::uart);
}
inline void uart_put(std::uint8_t c) noexcept { platform::uart_put(c); }

inline unsigned current_cpu() noexcept { return platform::current_cpu(); }
inline bool begin_cpu(unsigned) noexcept {
  platform::begin_cpu();
  platform::enable_interrupts();
  return true;
}
inline void mask_interrupts(bool on) noexcept { on ? platform::disable_interrupts() : platform::enable_interrupts(); }
inline void start_second_cpu() noexcept { platform::start_cpu(1); }
inline void stop_cpus() noexcept { platform::send_ipi(1 - current_cpu(), stop_vector); }
inline void code_written(std::uintptr_t, std::size_t) noexcept {} // An iret makes the CPU read the code again.

enum class event : std::uint8_t { exception, stop, port, nothing };
inline event what(unsigned long kind) noexcept {
  if (kind < 32)
    return event::exception;
  if (kind != stop_vector)
    return event::nothing;
  platform::end_of_interrupt();
  return event::stop;
}
inline reloco::optional<structo::debug::stop_reason> reason(unsigned long kind) noexcept {
  if (kind == 1)
    return hardware().take_reason();
  std::uintptr_t cr2;
  asm volatile("mov %%cr2, %0" : "=r"(cr2));
  return arch::decode(static_cast<unsigned>(kind), cr2);
}
inline constexpr std::uintptr_t nowhere = 0x5000'0000; ///< Not mapped.
[[noreturn]] inline void reset() noexcept { platform::reset(); }
inline void breakpoint() noexcept { asm volatile("int3"); }

[[gnu::noinline]] inline void atomic_add(volatile std::uint32_t *to, std::uint32_t n) noexcept {
  asm volatile("lock addl %1, %0" : "+m"(*to) : "r"(n) : "memory");
}

} // namespace board
