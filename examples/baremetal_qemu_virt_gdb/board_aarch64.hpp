// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board_aarch64.hpp
 * @brief What the GDB test kernel needs of an AArch64 virt board: the PL011 that GDB is connected to and its receive
 * interrupt, interrupts between CPUs through the GICv3, the second CPU, and the debug registers.
 */

#include "platform.hpp"

#include <structo/arch/arm/gicv3.hpp>
#include <structo/arch/arm64/debug_regs.hpp>
#include <structo/debug/gdb_arch.hpp>
#include <structo/mmio_space.hpp>

#include <reloco/array.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

extern "C" void second_start();

namespace board {

using arch = structo::debug::gdb_arm64;
using frame = arch::frame_type;
using hardware = structo::arch::arm64::debug_registers;

inline volatile std::uint32_t &uart(std::uintptr_t offset) noexcept {
  return *reinterpret_cast<volatile std::uint32_t *>(0x0900'0000 + offset);
}
inline reloco::optional<std::uint8_t> uart_get() noexcept {
  if ((uart(0x18) & (1u << 4)) != 0) // UARTFR.RXFE
    return reloco::nullopt;
  return static_cast<std::uint8_t>(uart(0));
}
inline void uart_put(std::uint8_t c) noexcept {
  while ((uart(0x18) & (1u << 5)) != 0) { // UARTFR.TXFF
  }
  uart(0) = c;
}

namespace detail {
namespace arm = structo::arch::arm;
inline structo::mmio_space_backend window(reinterpret_cast<void *>(0x0800'0000), 0x100'0000);
inline structo::io_space_ref<structo::device_io_space> regs(window);
inline arm::gicv3<platform::cpu_interface> gic(regs, 0, 0xA'0000);
inline reloco::array<arm::gic::line, 2048> lines;
inline reloco::array<arm::gicv3_cpu, 2> cpus{};
inline constexpr std::uint32_t stop_sgi = 1;
inline constexpr std::uint32_t uart_spi = 33;
} // namespace detail

inline unsigned current_cpu() noexcept {
  std::uint64_t v;
  asm volatile("mrs %0, mpidr_el1" : "=r"(v));
  return static_cast<unsigned>(v & 0xFF);
}

/** @brief Interrupts and debug exceptions of this CPU. */
inline bool begin_cpu(unsigned cpu) noexcept {
  using namespace detail;
  hardware().begin();
  if (cpu == 0) {
    arm::gic::config cfg;
    cfg.security = arm::gic::world::non_secure;
    const auto info = gic.probe();
    if (!info || info->line_slots() > lines.size() ||
        !gic.try_init(cfg, {lines.as_span().first(info->line_slots()), cpus.as_span()}))
      return false;
    if (!gic.set_target(uart_spi, 0) || !gic.set_enabled(uart_spi, true))
      return false;
    uart(0x30) = 0x301;   // UARTCR: UARTEN, TXE, RXE
    uart(0x38) = 1u << 4; // UARTIMSC.RXIM
  } else if (!gic.try_init_cpu(cpu)) {
    return false;
  }
  if (!gic.set_enabled(stop_sgi, true))
    return false;
  asm volatile("msr daifclr, #(8 | 2)"); // debug exceptions and interrupts
  return true;
}
inline void mask_interrupts(bool on) noexcept { on ? platform::disable_interrupts() : platform::enable_interrupts(); }
inline void start_second_cpu() noexcept {
  register std::uint64_t function asm("x0") = 0xC400'0003; // PSCI CPU_ON
  register std::uint64_t cpu asm("x1") = 1;
  register std::uint64_t entry asm("x2") = reinterpret_cast<std::uint64_t>(&second_start);
  register std::uint64_t context asm("x3") = 0;
  asm volatile("hvc #0" : "+r"(function), "+r"(cpu), "+r"(entry), "+r"(context)::"memory");
}
inline void stop_cpus() noexcept {
  const reloco::array<std::uint64_t, 1> others{std::uint64_t{1} << (1 - current_cpu())};
  (void)detail::gic.send_sgi(detail::stop_sgi, others.as_span(), detail::gic.own_group());
}
inline void code_written(std::uintptr_t at, std::size_t size) noexcept {
  for (std::uintptr_t line = at & ~std::uintptr_t{15}; line < at + size; line += 16)
    asm volatile("dc cvau, %0; dsb ish; ic ivau, %0; dsb ish; isb" ::"r"(line) : "memory");
}

enum class event : std::uint8_t { exception, stop, port, nothing };
/** @brief What this trap is; ends an interrupt. */
inline event what(unsigned long kind) noexcept {
  if (kind == 4)
    return event::exception;
  const auto ack = detail::gic.acknowledge();
  detail::gic.end_of_interrupt(ack);
  return ack.intid == detail::stop_sgi ? event::stop : ack.intid == detail::uart_spi ? event::port : event::nothing;
}
inline reloco::optional<structo::debug::stop_reason> reason(unsigned long) noexcept {
  std::uint64_t esr, far;
  asm volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(esr), "=r"(far));
  return arch::decode(esr, far);
}
inline constexpr std::uintptr_t nowhere = 0x3F00'0000; ///< No memory there.
/** @brief Restarts the machine; its memory stays as it is. */
[[noreturn]] inline void reset() noexcept {
  register std::uint64_t function asm("x0") = 0x8400'0009; // PSCI SYSTEM_RESET
  asm volatile("dsb sy; hvc #0" : "+r"(function)::"memory");
  for (;;) {
  }
}
inline void breakpoint() noexcept { asm volatile("brk #0"); }

/** @brief Adds with a load-exclusive and store-exclusive pair, which a debugger must not take apart. */
[[gnu::noinline]] inline void atomic_add(volatile std::uint32_t *to, std::uint32_t n) noexcept {
  std::uint32_t v, failed;
  asm volatile("1: ldxr %w0, [%2]; add %w0, %w0, %w3; stxr %w1, %w0, [%2]; cbnz %w1, 1b"
               : "=&r"(v), "=&r"(failed)
               : "r"(to), "r"(n)
               : "memory");
}

} // namespace board
