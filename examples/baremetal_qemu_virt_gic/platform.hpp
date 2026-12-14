// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file platform.hpp
 * @brief What the GIC test needs from the CPU, for AArch64 and AArch32: the Security state it booted in, interrupt
 * masking, the generic timer (counter, the virtual timer, the Secure physical timer) and leaving QEMU through
 * semihosting.
 */

#include <structo/arch/arm/gic_common.hpp>

#if defined(__aarch64__)
#include <structo/arch/arm64/gicv3_cpu_interface.hpp>
#else
#include <structo/arch/arm/gicv3_cpu_interface.hpp>
#endif

#include <cstdint>

namespace platform {

#if defined(__aarch64__)

using cpu_interface = structo::arch::arm64::gicv3_cpu_interface;

/** @brief The CPU interface for code running in @p secure state (AArch64: the level comes from CurrentEL). */
inline cpu_interface make_cpu_interface(bool /*secure*/) noexcept { return cpu_interface(); }

/** @brief Booted at EL3, i.e. QEMU's virt board has secure=on. */
inline bool booted_secure() noexcept {
  std::uint64_t el;
  asm volatile("mrs %0, CurrentEL" : "=r"(el));
  return ((el >> 2) & 3) == 3;
}

inline void enable_interrupts() noexcept { asm volatile("msr daifclr, #3" ::: "memory"); }
inline void disable_interrupts() noexcept { asm volatile("msr daifset, #3" ::: "memory"); }

inline std::uint64_t counter() noexcept {
  std::uint64_t v;
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v)::"memory");
  return v;
}
inline std::uint64_t frequency() noexcept {
  std::uint64_t v;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
  return v;
}

/** @brief The virtual timer (PPI 27) fires in @p ticks. */
inline void vtimer_start(std::uint32_t ticks) noexcept {
  asm volatile("msr cntv_tval_el0, %0; msr cntv_ctl_el0, %1; isb" ::"r"(std::uint64_t{ticks}), "r"(std::uint64_t{1})
               : "memory");
}
inline void vtimer_stop() noexcept { asm volatile("msr cntv_ctl_el0, xzr; isb" ::: "memory"); }

/** @brief The Secure physical timer (PPI 29) fires in @p ticks; EL3 only. */
inline void secure_timer_start(std::uint32_t ticks) noexcept {
  asm volatile("msr S3_7_C14_C2_0, %0; msr S3_7_C14_C2_1, %1; isb" ::"r"(std::uint64_t{ticks}), "r"(std::uint64_t{1})
               : "memory");
}

/** @brief Semihosting SYS_EXIT with ADP_Stopped_ApplicationExit and @p code. */
[[noreturn]] inline void exit(int code) noexcept {
  volatile std::uint64_t block[2] = {0x20026, static_cast<std::uint64_t>(code)};
  register std::uint64_t op asm("x0") = 0x18;
  register volatile std::uint64_t *arg asm("x1") = block;
  asm volatile("hlt #0xf000" ::"r"(op), "r"(arg) : "memory");
  for (;;)
    asm volatile("wfi");
}

#else // AArch32

using cpu_interface = structo::arch::arm::gicv3_cpu_interface;

/** @brief On qemu-system-arm EL3 is AArch32: the Secure PL1 modes are EL3. */
inline cpu_interface make_cpu_interface(bool secure) noexcept { return cpu_interface(secure); }

/** @brief The board has Security (ID_PFR1.Security), so the CPU started in Secure SVC. */
inline bool booted_secure() noexcept {
  std::uint32_t pfr1;
  asm volatile("mrc p15, 0, %0, c0, c1, 1" : "=r"(pfr1));
  return (pfr1 & 0xF0) != 0;
}

inline void enable_interrupts() noexcept { asm volatile("cpsie if" ::: "memory"); }
inline void disable_interrupts() noexcept { asm volatile("cpsid if" ::: "memory"); }

inline std::uint64_t counter() noexcept {
  std::uint64_t v;
  asm volatile("isb; mrrc p15, 1, %Q0, %R0, c14" : "=r"(v)::"memory"); // CNTVCT
  return v;
}
inline std::uint64_t frequency() noexcept {
  std::uint32_t v;
  asm volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(v)); // CNTFRQ
  return v;
}

inline void vtimer_start(std::uint32_t ticks) noexcept {
  asm volatile("mcr p15, 0, %0, c14, c3, 0; mcr p15, 0, %1, c14, c3, 1; isb" ::"r"(ticks), "r"(1u) : "memory");
}
inline void vtimer_stop() noexcept { asm volatile("mcr p15, 0, %0, c14, c3, 1; isb" ::"r"(0u) : "memory"); }

/** @brief In Secure state the CNTP registers are the Secure physical timer's (PPI 29). */
inline void secure_timer_start(std::uint32_t ticks) noexcept {
  asm volatile("mcr p15, 0, %0, c14, c2, 0; mcr p15, 0, %1, c14, c2, 1; isb" ::"r"(ticks), "r"(1u) : "memory");
}

/** @brief Semihosting SYS_EXIT_EXTENDED with ADP_Stopped_ApplicationExit and @p code. */
[[noreturn]] inline void exit(int code) noexcept {
  volatile std::uint32_t block[2] = {0x20026, static_cast<std::uint32_t>(code)};
  register std::uint32_t op asm("r0") = 0x20;
  register volatile std::uint32_t *arg asm("r1") = block;
  asm volatile("svc #0x123456" ::"r"(op), "r"(arg) : "memory");
  for (;;)
    asm volatile("wfi");
}

#endif

} // namespace platform
