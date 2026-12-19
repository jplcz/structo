// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file fpe_context.hpp
 * @brief `structo::arch::riscv::fpe_regs`: the RISC-V `F`/`D` extension register file -- `F0`-`F31` (32 64-bit
 * registers, the `D` extension per this repository's RV64 scope) plus `FCSR` -- as the `structo::arch::fp_regs`
 * composition of three blocks (see `structo/arch/fp_context.hpp`), and `vcpu_fpe_traits`, its
 * `vcpu_entry_guard` adapter.
 *
 * - `fpe_gate`: `sstatus.FS` (bits 13-14: `0` Off, `1` Initial, `2` Clean, `3` Dirty). While Off, every `F`/`D`
 *   instruction traps as an illegal instruction; any other value runs them. `enable()` sets Dirty, since real
 *   register content is about to be loaded; `disable()` sets Off.
 * - `fpe_bank`: `F0`-`F31`, one `FSD`/`FLD` each (RISC-V has no load/store-multiple for FP registers).
 * - `fpe_status`: `FCSR` (CSR `0x003`).
 *
 * Compose with residency tracking for `lazy_context_switcher`; the number of cores is the system's choice:
 * @code
 * struct my_fpe_traits : structo::arch::riscv::fpe_regs,
 *                        structo::arch::static_per_cpu_storage<8, void, std::size_t> {};
 * using fpe_switcher = structo::arch::lazy_context_switcher<my_fpe_traits>;
 * @endcode
 *
 * `vcpu_fpe_traits` assumes `sstatus.FS` is Dirty for the whole of guest execution (set once with the vCPU, see
 * `structo/arch/riscv/hyp_vm_regs.hpp`'s `vcpu_sysreg_traits`) and switches the state on every entry/exit:
 * @code
 * using fpe_guard = structo::hypervisor::vcpu_entry_guard<structo::arch::riscv::vcpu_fpe_traits>;
 * @endcode
 *
 * The layouts and the gate compile everywhere; the bank's `save()`/`restore()` exist only on a RISC-V target
 * (`__riscv`), and the register accesses run only there.
 */

#include <cstdint>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>

#include <structo/arch/fp_context.hpp>
#include <structo/arch/riscv/sysregs_generated.hpp>

namespace structo::arch::riscv {

/** @brief The gate block: `sstatus.FS`, Dirty when enabled, anything but Off counting as enabled. */
using fpe_gate =
    fp_field_gate<sysreg_raw::sstatus, sysreg_raw::sstatus::bits::fs, 0b11U, 0b00U, fp_gate_match::any_but_off>;

/** @brief The bank block: `F0`-`F31` (raw 64-bit lanes, no numeric interpretation). */
struct fpe_bank {
  struct state_type {
    reloco::array<std::uint64_t, 32> f{};
  };

#if defined(__riscv)
  static void save(state_type &state) noexcept {
    RELOCO_UNSAFE("stores 32 F registers into state.f: 32 uint64_t back to back (the layout check below)") {
      // clang-format off
      asm volatile("fsd f0,  0*8(%0)\n\t"
                   "fsd f1,  1*8(%0)\n\t"
                   "fsd f2,  2*8(%0)\n\t"
                   "fsd f3,  3*8(%0)\n\t"
                   "fsd f4,  4*8(%0)\n\t"
                   "fsd f5,  5*8(%0)\n\t"
                   "fsd f6,  6*8(%0)\n\t"
                   "fsd f7,  7*8(%0)\n\t"
                   "fsd f8,  8*8(%0)\n\t"
                   "fsd f9,  9*8(%0)\n\t"
                   "fsd f10, 10*8(%0)\n\t"
                   "fsd f11, 11*8(%0)\n\t"
                   "fsd f12, 12*8(%0)\n\t"
                   "fsd f13, 13*8(%0)\n\t"
                   "fsd f14, 14*8(%0)\n\t"
                   "fsd f15, 15*8(%0)\n\t"
                   "fsd f16, 16*8(%0)\n\t"
                   "fsd f17, 17*8(%0)\n\t"
                   "fsd f18, 18*8(%0)\n\t"
                   "fsd f19, 19*8(%0)\n\t"
                   "fsd f20, 20*8(%0)\n\t"
                   "fsd f21, 21*8(%0)\n\t"
                   "fsd f22, 22*8(%0)\n\t"
                   "fsd f23, 23*8(%0)\n\t"
                   "fsd f24, 24*8(%0)\n\t"
                   "fsd f25, 25*8(%0)\n\t"
                   "fsd f26, 26*8(%0)\n\t"
                   "fsd f27, 27*8(%0)\n\t"
                   "fsd f28, 28*8(%0)\n\t"
                   "fsd f29, 29*8(%0)\n\t"
                   "fsd f30, 30*8(%0)\n\t"
                   "fsd f31, 31*8(%0)"
                   :
                   : "r"(state.f.data())
                   : "memory");
      // clang-format on
    }
  }

  static void restore(const state_type &state) noexcept {
    RELOCO_UNSAFE("loads 32 F registers from state.f: 32 uint64_t back to back (the layout check below)") {
      // clang-format off
      asm volatile("fld f0,  0*8(%0)\n\t"
                   "fld f1,  1*8(%0)\n\t"
                   "fld f2,  2*8(%0)\n\t"
                   "fld f3,  3*8(%0)\n\t"
                   "fld f4,  4*8(%0)\n\t"
                   "fld f5,  5*8(%0)\n\t"
                   "fld f6,  6*8(%0)\n\t"
                   "fld f7,  7*8(%0)\n\t"
                   "fld f8,  8*8(%0)\n\t"
                   "fld f9,  9*8(%0)\n\t"
                   "fld f10, 10*8(%0)\n\t"
                   "fld f11, 11*8(%0)\n\t"
                   "fld f12, 12*8(%0)\n\t"
                   "fld f13, 13*8(%0)\n\t"
                   "fld f14, 14*8(%0)\n\t"
                   "fld f15, 15*8(%0)\n\t"
                   "fld f16, 16*8(%0)\n\t"
                   "fld f17, 17*8(%0)\n\t"
                   "fld f18, 18*8(%0)\n\t"
                   "fld f19, 19*8(%0)\n\t"
                   "fld f20, 20*8(%0)\n\t"
                   "fld f21, 21*8(%0)\n\t"
                   "fld f22, 22*8(%0)\n\t"
                   "fld f23, 23*8(%0)\n\t"
                   "fld f24, 24*8(%0)\n\t"
                   "fld f25, 25*8(%0)\n\t"
                   "fld f26, 26*8(%0)\n\t"
                   "fld f27, 27*8(%0)\n\t"
                   "fld f28, 28*8(%0)\n\t"
                   "fld f29, 29*8(%0)\n\t"
                   "fld f30, 30*8(%0)\n\t"
                   "fld f31, 31*8(%0)"
                   :
                   : "r"(state.f.data())
                   : "memory");
      // clang-format on
    }
  }
#endif // defined(__riscv)
};

static_assert(sizeof(fpe_bank::state_type) == 32 * 8, "F0-F31 back to back: the FSD/FLD offsets assume it");

/** @brief The status block: `FCSR`. */
using fpe_status = fp_sysreg_set<sysreg_raw::fcsr>;

/** @brief The `F`/`D` register file: the register-level half of `lazy_context`'s `Traits`. */
using fpe_regs = fp_regs<fpe_gate, fpe_bank, fpe_status>;

/** @brief `vcpu_entry_guard` adapter: switches `fpe_regs` on every entry/exit, the gate already open. */
using vcpu_fpe_traits = fp_vcpu_traits<fpe_regs>;

} // namespace structo::arch::riscv
