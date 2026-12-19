// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file vfp_context.hpp
 * @brief `structo::arch::arm::vfp_regs`: the AArch32 VFPv3-D32/NEON register file -- `D0`-`D31` (32
 * double-precision registers, 256 bytes) plus `FPSCR` -- as the `structo::arch::fp_regs` composition of three
 * blocks (see `structo/arch/fp_context.hpp`), and `vcpu_vfp_traits`, its `vcpu_entry_guard` adapter.
 *
 * - `vfp_gate`: `FPEXC.EN` (bit 30), the one latch gating every VFP/NEON instruction: while clear, each traps to
 *   the "Undefined Instruction" vector. The full 32-register file is assumed present.
 * - `vfp_bank`: `D0`-`D31`, as two 16-register `VSTMIA`/`VLDMIA` blocks (one instruction addresses at most 16
 *   consecutive `D` registers).
 * - `vfp_status`: `FPSCR`.
 *
 * Compose with residency tracking for `lazy_context_switcher`; the number of cores is the system's choice:
 * @code
 * struct my_vfp_traits : structo::arch::arm::vfp_regs,
 *                        structo::arch::static_per_cpu_storage<8, void, std::size_t> {};
 * using vfp_switcher = structo::arch::lazy_context_switcher<my_vfp_traits>;
 * @endcode
 *
 * `vcpu_vfp_traits` assumes `FPEXC.EN` is set for the whole of guest execution (set once with the vCPU, see
 * `structo/arch/arm/hyp_vm_regs.hpp`'s `vcpu_sysreg_traits`) and switches the state on every entry/exit:
 * @code
 * using vfp_guard = structo::hypervisor::vcpu_entry_guard<structo::arch::arm::vcpu_vfp_traits>;
 * @endcode
 *
 * The layouts and the gate compile everywhere; the bank's `save()`/`restore()` exist only on a 32-bit ARM target
 * (`__arm__` without `__aarch64__`), and the register accesses run only there.
 */

#include <cstdint>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>

#include <structo/arch/arm/sysregs_generated.hpp>
#include <structo/arch/fp_context.hpp>

namespace structo::arch::arm {

/** @brief The gate block: `FPEXC.EN`, set enabled, clear trapped. */
using vfp_gate = fp_field_gate<sysreg_raw::fpexc, sysreg_raw::fpexc::bits::en, 1U, 0U>;

/** @brief The bank block: `D0`-`D31` (raw 64-bit lanes, no numeric interpretation). */
struct vfp_bank {
  struct state_type {
    reloco::array<std::uint64_t, 32> d{};
  };

#if defined(__arm__) && !defined(__aarch64__)
  static void save(state_type &state) noexcept {
    RELOCO_UNSAFE("stores 32 D registers into state.d: 32 uint64_t back to back (the layout check below)") {
      std::uint64_t *dst = state.d.data();
      asm volatile("vstmia %0!, {d0-d15}\n\t"
                   "vstmia %0!, {d16-d31}"
                   : "+r"(dst)
                   :
                   : "memory");
    }
  }

  static void restore(const state_type &state) noexcept {
    RELOCO_UNSAFE("loads 32 D registers from state.d: 32 uint64_t back to back (the layout check below)") {
      const std::uint64_t *src = state.d.data();
      asm volatile("vldmia %0!, {d0-d15}\n\t"
                   "vldmia %0!, {d16-d31}"
                   : "+r"(src)
                   :
                   : "memory");
    }
  }
#endif // defined(__arm__) && !defined(__aarch64__)
};

static_assert(sizeof(vfp_bank::state_type) == 32 * 8, "D0-D31 back to back: VSTMIA/VLDMIA write them in order");

/** @brief The status block: `FPSCR`. */
using vfp_status = fp_sysreg_set<sysreg_raw::fpscr>;

/** @brief The VFP/NEON register file: the register-level half of `lazy_context`'s `Traits`. */
using vfp_regs = fp_regs<vfp_gate, vfp_bank, vfp_status>;

/** @brief `vcpu_entry_guard` adapter: switches `vfp_regs` on every entry/exit, the gate already open. */
using vcpu_vfp_traits = fp_vcpu_traits<vfp_regs>;

} // namespace structo::arch::arm
