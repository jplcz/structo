// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file fpsimd_context.hpp
 * @brief `structo::arch::arm64::fpsimd_regs`: the AArch64 FPSIMD register file -- `V0`-`V31` (32 128-bit
 * registers, 512 bytes) plus `FPSR`/`FPCR` -- as the `structo::arch::fp_regs` composition of three blocks (see
 * `structo/arch/fp_context.hpp`), and `vcpu_fpsimd_traits`, its `vcpu_entry_guard` adapter.
 *
 * - `fpsimd_gate`: `CPACR_EL1.FPEN` (bits 20-21). `0b11` lets EL0 and EL1 run FPSIMD instructions; `0b00`
 *   traps them to the "Advanced SIMD and floating-point" exception, through the EL1 vector like an undefined
 *   instruction. `0b01` still traps EL0, so only `0b11` counts as enabled.
 * - `fpsimd_bank`: `V0`-`V31`, moved as 16 `STP`/`LDP <Qn>, <Qn+1>` pairs, the widest one instruction
 *   addresses.
 * - `fpsimd_status`: `FPSR` and `FPCR`.
 *
 * Compose with residency tracking for `lazy_context_switcher`; the number of cores is the system's choice:
 * @code
 * struct my_fpsimd_traits : structo::arch::arm64::fpsimd_regs,
 *                           structo::arch::static_per_cpu_storage<8, void, std::size_t> {};
 * using fpsimd_switcher = structo::arch::lazy_context_switcher<my_fpsimd_traits>;
 * @endcode
 *
 * `vcpu_fpsimd_traits` assumes `CPACR_EL1.FPEN` is `0b11` for the whole of guest execution (set once with the
 * vCPU, see `structo/arch/arm64/hyp_vm_regs.hpp`'s `vcpu_sysreg_traits`) and switches the state on every
 * entry/exit:
 * @code
 * using fpsimd_guard = structo::hypervisor::vcpu_entry_guard<structo::arch::arm64::vcpu_fpsimd_traits>;
 * @endcode
 *
 * The layouts and the gate compile everywhere; the bank's `save()`/`restore()` exist only on an AArch64 target
 * (`__aarch64__`), and the register accesses run only there.
 */

#include <cstdint>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>

#include <structo/arch/arm64/sysregs_generated.hpp>
#include <structo/arch/fp_context.hpp>

namespace structo::arch::arm64 {

/** @brief The gate block: `CPACR_EL1.FPEN`, `0b11` enabled, `0b00` trapped. */
using fpsimd_gate = fp_field_gate<sysreg_raw::cpacr_el1, sysreg_raw::cpacr_el1::bits::fpen, 0b11U, 0b00U>;

/** @brief The bank block: `V0`-`V31`. */
struct fpsimd_bank {
  /** @brief One 128-bit vector register's raw storage (no numeric interpretation). */
  struct alignas(16) qreg {
    std::uint64_t lo{0};
    std::uint64_t hi{0};
  };

  struct state_type {
    reloco::array<qreg, 32> v{};
  };

#if defined(__aarch64__)
  static void save(state_type &state) noexcept {
    RELOCO_UNSAFE("stores 32 Q registers into state.v: 32 16-byte-aligned qregs back to back (the layout checks "
                  "below)") {
      asm volatile("stp q0, q1,   [%0, #16 * 0]\n\t"
                   "stp q2, q3,   [%0, #16 * 2]\n\t"
                   "stp q4, q5,   [%0, #16 * 4]\n\t"
                   "stp q6, q7,   [%0, #16 * 6]\n\t"
                   "stp q8, q9,   [%0, #16 * 8]\n\t"
                   "stp q10, q11, [%0, #16 * 10]\n\t"
                   "stp q12, q13, [%0, #16 * 12]\n\t"
                   "stp q14, q15, [%0, #16 * 14]\n\t"
                   "stp q16, q17, [%0, #16 * 16]\n\t"
                   "stp q18, q19, [%0, #16 * 18]\n\t"
                   "stp q20, q21, [%0, #16 * 20]\n\t"
                   "stp q22, q23, [%0, #16 * 22]\n\t"
                   "stp q24, q25, [%0, #16 * 24]\n\t"
                   "stp q26, q27, [%0, #16 * 26]\n\t"
                   "stp q28, q29, [%0, #16 * 28]\n\t"
                   "stp q30, q31, [%0, #16 * 30]"
                   :
                   : "r"(state.v.data())
                   : "memory");
    }
  }

  static void restore(const state_type &state) noexcept {
    RELOCO_UNSAFE("loads 32 Q registers from state.v: 32 16-byte-aligned qregs back to back (the layout checks "
                  "below)") {
      asm volatile("ldp q0, q1,   [%0, #16 * 0]\n\t"
                   "ldp q2, q3,   [%0, #16 * 2]\n\t"
                   "ldp q4, q5,   [%0, #16 * 4]\n\t"
                   "ldp q6, q7,   [%0, #16 * 6]\n\t"
                   "ldp q8, q9,   [%0, #16 * 8]\n\t"
                   "ldp q10, q11, [%0, #16 * 10]\n\t"
                   "ldp q12, q13, [%0, #16 * 12]\n\t"
                   "ldp q14, q15, [%0, #16 * 14]\n\t"
                   "ldp q16, q17, [%0, #16 * 16]\n\t"
                   "ldp q18, q19, [%0, #16 * 18]\n\t"
                   "ldp q20, q21, [%0, #16 * 20]\n\t"
                   "ldp q22, q23, [%0, #16 * 22]\n\t"
                   "ldp q24, q25, [%0, #16 * 24]\n\t"
                   "ldp q26, q27, [%0, #16 * 26]\n\t"
                   "ldp q28, q29, [%0, #16 * 28]\n\t"
                   "ldp q30, q31, [%0, #16 * 30]"
                   :
                   : "r"(state.v.data())
                   : "memory");
    }
  }
#endif // defined(__aarch64__)
};

static_assert(sizeof(fpsimd_bank::qreg) == 16 && alignof(fpsimd_bank::qreg) == 16, "one Q register: 16 bytes");
static_assert(sizeof(fpsimd_bank::state_type) == 32 * 16, "V0-V31 back to back: the STP/LDP offsets assume it");

/** @brief The status block: `FPSR` and `FPCR`. */
using fpsimd_status = fp_sysreg_set<sysreg_raw::fpsr, sysreg_raw::fpcr>;

/** @brief The FPSIMD register file: the register-level half of `lazy_context`'s `Traits`. */
using fpsimd_regs = fp_regs<fpsimd_gate, fpsimd_bank, fpsimd_status>;

/** @brief `vcpu_entry_guard` adapter: switches `fpsimd_regs` on every entry/exit, the gate already open. */
using vcpu_fpsimd_traits = fp_vcpu_traits<fpsimd_regs>;

} // namespace structo::arch::arm64
