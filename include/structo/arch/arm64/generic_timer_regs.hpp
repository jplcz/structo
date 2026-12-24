// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file generic_timer_regs.hpp
 * @brief The AArch64 system registers of the generic timer, as register policies of
 * `structo::arch::arm::generic_timer` (one type per timer), `generic_counter` and `generic_timer_control`. See
 * `arm/generic_timer.hpp` for which level may use which.
 *
 * `accessible()` refuses a timer below its level (`CurrentEL`): the EL2 timers below EL2, the Secure EL2 ones below
 * EL2 too. It cannot tell a Non-secure EL1 (which never reaches the Secure physical timer) from a Secure one, nor
 * what EL2 and EL3 allow: those trap.
 */

#include "../arm/generic_timer.hpp"
#include "sysregs_generated.hpp"

#include <cstdint>
#include <reloco/lifetime.hpp>

#if defined(__aarch64__)

namespace structo::arch::arm64 {

namespace generic_timer_detail {

[[nodiscard]] inline unsigned current_el() noexcept {
  std::uint64_t el;
  asm volatile("mrs %0, CurrentEL" : "=r"(el));
  return static_cast<unsigned>((el >> 2) & 3);
}
inline void isb() noexcept { asm volatile("isb" ::: "memory"); }

/** The counter a timer compares with; read after an ISB, so not ahead of earlier instructions. */
template <bool Virtual> [[nodiscard]] inline std::uint64_t count() noexcept {
  isb();
  if constexpr (Virtual)
    return sysreg_raw::cntvct_el0::read().raw;
  else
    return sysreg_raw::cntpct_el0::read().raw;
}

/** One timer: its control and compare registers, the count it compares with, the lowest level that may use it. */
template <arm::generic_timer_kind Kind, typename Ctl, typename Cval, bool Virtual, unsigned MinEl> struct timer_regs {
  static constexpr arm::generic_timer_kind kind = Kind;

  [[nodiscard]] bool accessible() const noexcept { return current_el() >= MinEl; }
  [[nodiscard]] std::uint64_t frequency() const noexcept { return sysreg_raw::cntfrq_el0::read().raw; }
  [[nodiscard]] std::uint64_t count() const noexcept { return generic_timer_detail::count<Virtual>(); }
  [[nodiscard]] std::uint32_t ctl() const noexcept { return static_cast<std::uint32_t>(Ctl::read().raw); }
  void set_ctl(std::uint32_t value) const noexcept {
    RELOCO_UNSAFE("a timer register only schedules interrupts: no memory changes value") { Ctl{value}.write(); }
    isb();
  }
  [[nodiscard]] std::uint64_t cval() const noexcept { return Cval::read().raw; }
  void set_cval(std::uint64_t value) const noexcept {
    RELOCO_UNSAFE("a timer register only schedules interrupts: no memory changes value") { Cval{value}.write(); }
    isb();
  }
};

template <bool Virtual> struct counter_regs {
  [[nodiscard]] bool accessible() const noexcept { return true; } // EL1's physical count: if EL2 allows.
  [[nodiscard]] std::uint64_t frequency() const noexcept { return sysreg_raw::cntfrq_el0::read().raw; }
  [[nodiscard]] std::uint64_t count() const noexcept { return generic_timer_detail::count<Virtual>(); }
};

} // namespace generic_timer_detail

using arm::generic_timer_kind;

/** @brief The EL1 physical timer (`CNTP_*_EL0`, PPI 30). At EL1 only if EL2 allows (`CNTHCTL_EL2`). */
using el1_physical_timer = generic_timer_detail::timer_regs<generic_timer_kind::el1_physical, sysreg_raw::cntp_ctl_el0,
                                                            sysreg_raw::cntp_cval_el0, false, 1>;
/** @brief The EL1 virtual timer (`CNTV_*_EL0`, PPI 27), against `CNTVCT_EL0`. */
using el1_virtual_timer = generic_timer_detail::timer_regs<generic_timer_kind::el1_virtual, sysreg_raw::cntv_ctl_el0,
                                                           sysreg_raw::cntv_cval_el0, true, 1>;
/** @brief The EL2 physical timer (`CNTHP_*_EL2`, PPI 26). */
using el2_physical_timer = generic_timer_detail::timer_regs<generic_timer_kind::el2_physical, sysreg_raw::cnthp_ctl_el2,
                                                            sysreg_raw::cnthp_cval_el2, false, 2>;
/** @brief The EL2 virtual timer (`CNTHV_*_EL2`, PPI 28; FEAT_VHE). Its virtual offset is zero: it compares with the
 * physical count, even where `CNTVCT_EL0` as EL2 reads it has `CNTVOFF_EL2` taken off (`HCR_EL2.E2H` clear). */
using el2_virtual_timer = generic_timer_detail::timer_regs<generic_timer_kind::el2_virtual, sysreg_raw::cnthv_ctl_el2,
                                                           sysreg_raw::cnthv_cval_el2, false, 2>;
/** @brief The Secure physical timer (`CNTPS_*_EL1`, PPI 29): EL3, and Secure EL1 if `SCR_EL3.ST` allows. */
using secure_el1_physical_timer =
    generic_timer_detail::timer_regs<generic_timer_kind::secure_el1_physical, sysreg_raw::cntps_ctl_el1,
                                     sysreg_raw::cntps_cval_el1, false, 1>;
/** @brief The Secure EL2 physical timer (`CNTHPS_*_EL2`, PPI 20; FEAT_SEL2). */
using secure_el2_physical_timer =
    generic_timer_detail::timer_regs<generic_timer_kind::secure_el2_physical, sysreg_raw::cnthps_ctl_el2,
                                     sysreg_raw::cnthps_cval_el2, false, 2>;
/** @brief The Secure EL2 virtual timer (`CNTHVS_*_EL2`, PPI 19; FEAT_SEL2). Like `el2_virtual_timer`, its virtual
 * offset is zero: it compares with the physical count. */
using secure_el2_virtual_timer =
    generic_timer_detail::timer_regs<generic_timer_kind::secure_el2_virtual, sysreg_raw::cnthvs_ctl_el2,
                                     sysreg_raw::cnthvs_cval_el2, false, 2>;

/** @brief `CNTPCT_EL0`. At EL1 only if EL2 allows (`CNTHCTL_EL2`). */
using physical_counter = generic_timer_detail::counter_regs<false>;
/** @brief `CNTVCT_EL0`: the physical count minus `CNTVOFF_EL2`. */
using virtual_counter = generic_timer_detail::counter_regs<true>;

/** @brief The controls (`CNTFRQ_EL0`, `SCR_EL3.ST`, `CNTHCTL_EL2`, `CNTVOFF_EL2`, `CNTKCTL_EL1`) at `CurrentEL`. */
struct generic_timer_control_regs {
  static constexpr bool has_secure_el1_control = true;

  [[nodiscard]] unsigned level() const noexcept { return generic_timer_detail::current_el(); }
  [[nodiscard]] std::uint64_t cntfrq() const noexcept { return sysreg_raw::cntfrq_el0::read().raw; }
  void set_cntfrq(std::uint64_t v) const noexcept { write<sysreg_raw::cntfrq_el0>(v); }
  [[nodiscard]] std::uint64_t scr() const noexcept { return sysreg_raw::scr_el3::read().raw; }
  void set_scr(std::uint64_t v) const noexcept { write<sysreg_raw::scr_el3>(v); }
  [[nodiscard]] std::uint64_t cnthctl() const noexcept { return sysreg_raw::cnthctl_el2::read().raw; }
  void set_cnthctl(std::uint64_t v) const noexcept { write<sysreg_raw::cnthctl_el2>(v); }
  /** `HCR_EL2.E2H` (bit 34): readable at EL2 and EL3. */
  [[nodiscard]] bool e2h() const noexcept { return ((sysreg_raw::hcr_el2::read().raw >> 34) & 1u) != 0; }
  [[nodiscard]] std::uint64_t cntvoff() const noexcept { return sysreg_raw::cntvoff_el2::read().raw; }
  void set_cntvoff(std::uint64_t v) const noexcept { write<sysreg_raw::cntvoff_el2>(v); }
  [[nodiscard]] std::uint64_t cntkctl() const noexcept { return sysreg_raw::cntkctl_el1::read().raw; }
  void set_cntkctl(std::uint64_t v) const noexcept { write<sysreg_raw::cntkctl_el1>(v); }

private:
  template <typename Reg> static void write(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("a timer register only schedules interrupts: no memory changes value") { Reg{v}.write(); }
    generic_timer_detail::isb();
  }
};

/** @brief Whether this CPU implements EL2 (`ID_AA64PFR0_EL1.EL2`). */
[[nodiscard]] inline bool has_el2() noexcept { return ((sysreg_raw::id_aa64pfr0_el1::read().raw >> 8) & 0xF) != 0; }
/** @brief Whether this CPU has the EL2 virtual timer: EL2, with FEAT_VHE (`ID_AA64MMFR1_EL1.VH`; a CPU may report
 * VHE with EL2 left out, as QEMU's does). */
[[nodiscard]] inline bool has_el2_virtual_timer() noexcept {
  return has_el2() && ((sysreg_raw::id_aa64mmfr1_el1::read().raw >> 8) & 0xF) != 0;
}
/** @brief Whether this CPU has the Secure EL2 timers (FEAT_SEL2: `ID_AA64PFR0_EL1.SEL2`). */
[[nodiscard]] inline bool has_secure_el2_timers() noexcept {
  return has_el2() && ((sysreg_raw::id_aa64pfr0_el1::read().raw >> 36) & 0xF) != 0;
}

} // namespace structo::arch::arm64

#endif // defined(__aarch64__)
