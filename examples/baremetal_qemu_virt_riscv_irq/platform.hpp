// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file platform.hpp
 * @brief What the RISC-V interrupt controller test needs from the hart and QEMU's virt board: interrupt masking per
 * privilege level, the time counter (10 MHz on virt), the NS16550 UART (source 10), the Goldfish RTC (source 11) and
 * leaving QEMU through its test device (SiFive's "test finisher").
 */

#include <structo/arch/riscv/irq_common.hpp>

#include <cstdint>

namespace platform {

using structo::arch::riscv::irq::privilege;

/** @brief Unmasks the external interrupt of @p Level (and interrupts at that level). */
template <privilege Level> inline void enable_interrupts() noexcept {
  if constexpr (Level == privilege::machine)
    asm volatile("csrs mie, %0; csrsi mstatus, 8" ::"r"(1ul << 11) : "memory");
  else
    asm volatile("csrs sie, %0; csrsi sstatus, 2" ::"r"(1ul << 9) : "memory");
}
template <privilege Level> inline void disable_interrupts() noexcept {
  if constexpr (Level == privilege::machine)
    asm volatile("csrci mstatus, 8" ::: "memory");
  else
    asm volatile("csrci sstatus, 2" ::: "memory");
}

/** @brief Unmasks / masks local interrupts of machine level (`mie`) or supervisor level (`sie`): the software and
 * timer interrupts the ACLINT raises. */
inline constexpr unsigned long mie_msie = 1ul << 3; // Machine software interrupt (MSWI / CLINT msip)
inline constexpr unsigned long mie_mtie = 1ul << 7; // Machine timer interrupt (MTIMER)
inline constexpr unsigned long sie_ssie = 1ul << 1; // Supervisor software interrupt (SSWI)
inline void mie_set(unsigned long bits) noexcept { asm volatile("csrs mie, %0" ::"r"(bits) : "memory"); }
inline void mie_clear(unsigned long bits) noexcept { asm volatile("csrc mie, %0" ::"r"(bits) : "memory"); }
inline void sie_set(unsigned long bits) noexcept { asm volatile("csrs sie, %0" ::"r"(bits) : "memory"); }
inline void sie_clear(unsigned long bits) noexcept { asm volatile("csrc sie, %0" ::"r"(bits) : "memory"); }

/** @brief The time counter (`time`; supervisor level reads it once `mcounteren.TM` is set). */
inline std::uint64_t counter() noexcept {
#if __riscv_xlen == 64
  std::uint64_t v;
  asm volatile("csrr %0, time" : "=r"(v)::"memory");
  return v;
#else
  std::uint32_t hi, lo, hi2;
  do {
    asm volatile("csrr %0, timeh" : "=r"(hi)::"memory");
    asm volatile("csrr %0, time" : "=r"(lo)::"memory");
    asm volatile("csrr %0, timeh" : "=r"(hi2)::"memory");
  } while (hi != hi2);
  return (std::uint64_t{hi} << 32) | lo;
#endif
}
inline constexpr std::uint32_t ticks_per_ms = 10'000; // virt: timebase-frequency 10 MHz

// NS16550 at 0x1000'0000, byte registers.
inline constexpr std::uintptr_t uart = 0x1000'0000;
inline constexpr std::uint32_t uart_source = 10;
inline volatile std::uint8_t &uart_reg(std::uint32_t offset) noexcept {
  return *reinterpret_cast<volatile std::uint8_t *>(uart + offset);
}
inline constexpr std::uint32_t uart_thr = 0, uart_ier = 1, uart_lsr = 5;
inline constexpr std::uint8_t ier_thre = 1u << 1; // Transmitter-holding-register-empty interrupt
inline constexpr std::uint8_t lsr_thre = 1u << 5;

// Goldfish RTC at 0x10'1000: an alarm in nanoseconds; its interrupt stays asserted until cleared.
inline constexpr std::uintptr_t rtc = 0x10'1000;
inline constexpr std::uint32_t rtc_source = 11;
inline volatile std::uint32_t &rtc_reg(std::uint32_t offset) noexcept {
  return *reinterpret_cast<volatile std::uint32_t *>(rtc + offset);
}
/** @brief The RTC interrupts in @p ms milliseconds. */
inline void rtc_alarm_in(std::uint32_t ms) noexcept {
  const std::uint32_t lo = rtc_reg(0x00); // TIME_LOW latches TIME_HIGH
  const std::uint32_t hi = rtc_reg(0x04);
  const std::uint64_t at = ((std::uint64_t{hi} << 32) | lo) + std::uint64_t{ms} * 1'000'000u;
  rtc_reg(0x10) = 1; // IRQ_ENABLED
  rtc_reg(0x0C) = static_cast<std::uint32_t>(at >> 32);
  rtc_reg(0x08) = static_cast<std::uint32_t>(at); // ALARM_LOW arms it
}
inline void rtc_clear() noexcept { rtc_reg(0x1C) = 1; } // CLEAR_INTERRUPT

/** @brief Ends the run: QEMU exits with status 0 for @p code 0, @p code otherwise. */
[[noreturn]] inline void exit(int code) noexcept {
  volatile std::uint32_t *finisher = reinterpret_cast<volatile std::uint32_t *>(0x10'0000);
  *finisher = code == 0 ? 0x5555u : ((static_cast<std::uint32_t>(code) << 16) | 0x3333u);
  for (;;)
    asm volatile("wfi");
}

} // namespace platform
