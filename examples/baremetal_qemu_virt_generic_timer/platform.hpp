// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file platform.hpp
 * @brief What the generic timer test needs from the CPU, for AArch64 and AArch32: the timer register policies and
 * GIC CPU interface of the architecture, the level the CPU booted at and the levels it has, interrupt masking and
 * routing, the calls to a higher level (SMC, HVC), decoding a trap from the level below, and leaving QEMU through
 * semihosting.
 */

#include <structo/arch/arm/generic_timer.hpp>

#if defined(__aarch64__)
#include <structo/arch/arm64/generic_timer_regs.hpp>
#include <structo/arch/arm64/gicv3_cpu_interface.hpp>
#else
#include <structo/arch/arm/generic_timer_regs.hpp>
#include <structo/arch/arm/gicv3_cpu_interface.hpp>
#endif

#include <cstdint>

namespace platform {

/** @brief A synchronous exception from the level below: its class, and the SMC/HVC immediate. */
struct trap {
  std::uint32_t ec = 0;
  std::uint32_t imm = 0;
};

#if defined(__aarch64__)

namespace regs = structo::arch::arm64;
using cpu_interface = structo::arch::arm64::gicv3_cpu_interface;
inline cpu_interface make_cpu_interface(bool /*secure*/) noexcept { return cpu_interface(); }

/** @brief The Secure physical timer: `CNTPS` (EL3, and Secure EL1 if `SCR_EL3.ST`). */
using secure_timer = regs::secure_el1_physical_timer;
/** @brief AArch64 has a Secure EL1 of its own below EL3. */
inline constexpr bool has_secure_el1 = true;

inline constexpr std::uint32_t ec_hvc = 0x16;
inline constexpr std::uint32_t ec_smc = 0x17;
inline bool is_trapped_access(std::uint32_t ec) noexcept { return ec == 0x18; } // MSR/MRS

inline unsigned current_level() noexcept {
  std::uint64_t el;
  asm volatile("mrs %0, CurrentEL" : "=r"(el));
  return static_cast<unsigned>((el >> 2) & 3);
}
inline unsigned boot_level() noexcept { return current_level(); }
inline bool has_el2() noexcept { return regs::has_el2(); }
inline bool has_el2_virtual_timer() noexcept { return regs::has_el2_virtual_timer(); }

inline void enable_interrupts() noexcept { asm volatile("msr daifclr, #3" ::: "memory"); }
inline void disable_interrupts() noexcept { asm volatile("msr daifset, #3" ::: "memory"); }

/** @brief EL2: lower levels are AArch64 (RW); physical IRQs are taken at EL2 (IMO) or left to EL1. */
inline void route_irqs_to_el2(bool to_el2) noexcept {
  const std::uint64_t hcr = (std::uint64_t{1} << 31) | (to_el2 ? (1u << 4) : 0u);
  asm volatile("msr hcr_el2, %0; isb" ::"r"(hcr) : "memory");
}

/** @brief The virtual count, for the test's own timeouts (every level may read it). */
inline std::uint64_t counter() noexcept {
  std::uint64_t v;
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v)::"memory");
  return v;
}
inline std::uint64_t physical_count() noexcept {
  std::uint64_t v;
  asm volatile("isb; mrs %0, cntpct_el0" : "=r"(v)::"memory");
  return v;
}
inline std::uint64_t frequency() noexcept {
  std::uint64_t v;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
  return v;
}

/** @brief SMC #1 / HVC #1: ask the level above for timer access. SMC #0: Secure EL1 is done. */
inline void smc_grant() noexcept { asm volatile("smc #1" ::: "memory"); }
inline void smc_done() noexcept { asm volatile("smc #0" ::: "memory"); }
inline void hvc_grant() noexcept { asm volatile("hvc #1" ::: "memory"); }

/** @brief What the level below did, read at EL3 or EL2. */
inline trap lower_trap() noexcept {
  std::uint64_t esr;
  if (current_level() == 3)
    asm volatile("mrs %0, esr_el3" : "=r"(esr));
  else
    asm volatile("mrs %0, esr_el2" : "=r"(esr));
  return {static_cast<std::uint32_t>(esr >> 26) & 0x3F, static_cast<std::uint32_t>(esr & 0xFFFF)};
}
/** @brief Returns past the trapped instruction. */
inline void skip_trapped() noexcept {
  std::uint64_t elr;
  if (current_level() == 3) {
    asm volatile("mrs %0, elr_el3" : "=r"(elr));
    asm volatile("msr elr_el3, %0" ::"r"(elr + 4));
  } else {
    asm volatile("mrs %0, elr_el2" : "=r"(elr));
    asm volatile("msr elr_el2, %0" ::"r"(elr + 4));
  }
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

namespace regs = structo::arch::arm;
using cpu_interface = structo::arch::arm::gicv3_cpu_interface;
/** @brief On qemu-system-arm EL3 is AArch32: the Secure PL1 modes are EL3. */
inline cpu_interface make_cpu_interface(bool secure) noexcept { return cpu_interface(secure); }

/** @brief The Secure physical timer: `CNTP` in Secure state. */
using secure_timer = regs::secure_physical_timer;
/** @brief With EL3 in AArch32, the Secure PL1 modes are EL3: there is no Secure EL1 of its own. */
inline constexpr bool has_secure_el1 = false;

inline constexpr std::uint32_t ec_hvc = 0x12;
inline constexpr std::uint32_t ec_smc = 0x13;
inline bool is_trapped_access(std::uint32_t ec) noexcept { return ec == 0x03 || ec == 0x04; } // MCR/MRC, MCRR/MRRC

inline std::uint32_t id_pfr1() noexcept {
  std::uint32_t v;
  asm volatile("mrc p15, 0, %0, c0, c1, 1" : "=r"(v));
  return v;
}
inline std::uint32_t mode() noexcept {
  std::uint32_t cpsr;
  asm volatile("mrs %0, cpsr" : "=r"(cpsr));
  return cpsr & 0x1F;
}
/** @brief Hyp mode is EL2; a CPU with Security starts in Secure SVC, which is EL3; otherwise SVC is EL1. */
inline unsigned boot_level() noexcept { return mode() == 0x1A ? 2u : (id_pfr1() & 0xF0) != 0 ? 3u : 1u; }
inline bool has_el2() noexcept { return (id_pfr1() & 0xF000) != 0; }
inline bool has_el2_virtual_timer() noexcept { return false; }

inline void enable_interrupts() noexcept { asm volatile("cpsie if" ::: "memory"); }
inline void disable_interrupts() noexcept { asm volatile("cpsid if" ::: "memory"); }

/** @brief Hyp mode: physical IRQs are taken in Hyp mode (HCR.IMO) or left to Non-secure PL1. */
inline void route_irqs_to_el2(bool to_el2) noexcept {
  asm volatile("mcr p15, 4, %0, c1, c1, 0; isb" ::"r"(to_el2 ? (1u << 4) : 0u) : "memory");
}

inline std::uint64_t counter() noexcept {
  std::uint64_t v;
  asm volatile("isb; mrrc p15, 1, %Q0, %R0, c14" : "=r"(v)::"memory"); // CNTVCT
  return v;
}
inline std::uint64_t physical_count() noexcept {
  std::uint64_t v;
  asm volatile("isb; mrrc p15, 0, %Q0, %R0, c14" : "=r"(v)::"memory"); // CNTPCT
  return v;
}
inline std::uint64_t frequency() noexcept {
  std::uint32_t v;
  asm volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(v)); // CNTFRQ
  return v;
}

inline void smc_grant() noexcept {}
inline void smc_done() noexcept {}
inline void hvc_grant() noexcept { asm volatile("hvc #1" ::: "memory"); }

/** @brief What Non-secure PL1 did, read in Hyp mode (HSR). */
inline trap lower_trap() noexcept {
  std::uint32_t hsr;
  asm volatile("mrc p15, 4, %0, c5, c2, 0" : "=r"(hsr));
  return {hsr >> 26, hsr & 0xFFFF};
}
/** @brief Returns past the trapped instruction (HSR.IL: 4 or 2 bytes). */
inline void skip_trapped() noexcept {
  std::uint32_t hsr, elr;
  asm volatile("mrc p15, 4, %0, c5, c2, 0" : "=r"(hsr));
  asm volatile("mrs %0, elr_hyp" : "=r"(elr));
  asm volatile("msr elr_hyp, %0" ::"r"(elr + (((hsr >> 25) & 1u) != 0 ? 4u : 2u)));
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

inline std::uint64_t ticks_per_ms() noexcept { return frequency() / 1000; }

} // namespace platform
