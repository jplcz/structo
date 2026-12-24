// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file generic_timer_regs.hpp
 * @brief The AArch32 (CP15) registers of the generic timer, as register policies of `generic_timer`,
 * `generic_counter` and `generic_timer_control` (`generic_timer.hpp`).
 *
 * AArch32 has no `CNTPS` registers: in Secure state the `CNTP` registers are the Secure physical timer's (PPI 29),
 * which `secure_physical_timer` names; in Non-secure state they are the EL1 physical timer's (PPI 30). With EL3 in
 * AArch32 (as on QEMU's `qemu-system-arm` with Security), the Secure PL1 modes are EL3. The EL2 timer (`CNTHP`) is
 * Hyp mode's, and Monitor mode's while `SCR.NS` is 1. AArch32 has no EL2 virtual timer and no Secure EL2.
 *
 * `accessible()` knows the mode: it refuses everything in User mode, and the EL2 timer outside Hyp and Monitor
 * mode. It cannot tell which world a PL1 mode is in.
 */

#include "generic_timer.hpp"
#include "sysregs_generated.hpp"

#include <cstdint>
#include <reloco/lifetime.hpp>

#if defined(__arm__) && !defined(__aarch64__)

namespace structo::arch::arm {

namespace generic_timer_detail {

inline constexpr std::uint32_t mode_user = 0x10;
inline constexpr std::uint32_t mode_monitor = 0x16;
inline constexpr std::uint32_t mode_hyp = 0x1A;

[[nodiscard]] inline std::uint32_t mode() noexcept {
  std::uint32_t cpsr;
  asm volatile("mrs %0, cpsr" : "=r"(cpsr));
  return cpsr & 0x1F;
}
inline void isb() noexcept { asm volatile("isb" ::: "memory"); }

template <bool Virtual> [[nodiscard]] inline std::uint64_t count() noexcept {
  isb();
  if constexpr (Virtual)
    return sysreg_raw::cntvct::read().raw;
  else
    return sysreg_raw::cntpct::read().raw;
}

template <generic_timer_kind Kind, typename Ctl, typename Cval, bool Virtual, bool Hyp> struct timer_regs {
  static constexpr generic_timer_kind kind = Kind;

  [[nodiscard]] bool accessible() const noexcept {
    const std::uint32_t m = mode();
    if constexpr (Hyp)
      return m == mode_hyp || m == mode_monitor;
    else
      return m != mode_user;
  }
  [[nodiscard]] std::uint64_t frequency() const noexcept { return sysreg_raw::cntfrq::read().raw; }
  [[nodiscard]] std::uint64_t count() const noexcept { return generic_timer_detail::count<Virtual>(); }
  [[nodiscard]] std::uint32_t ctl() const noexcept { return Ctl::read().raw; }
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
  [[nodiscard]] bool accessible() const noexcept { return mode() != mode_user; }
  [[nodiscard]] std::uint64_t frequency() const noexcept { return sysreg_raw::cntfrq::read().raw; }
  [[nodiscard]] std::uint64_t count() const noexcept { return generic_timer_detail::count<Virtual>(); }
};

} // namespace generic_timer_detail

/** @brief The EL1 physical timer (`CNTP`, PPI 30) from Non-secure PL1 (if Hyp allows: `CNTHCTL.PL1PCEN`) or Hyp. */
using el1_physical_timer = generic_timer_detail::timer_regs<generic_timer_kind::el1_physical, sysreg_raw::cntp_ctl,
                                                            sysreg_raw::cntp_cval, false, false>;
/** @brief The Secure physical timer: `CNTP` from a Secure PL1 mode (PPI 29). */
using secure_physical_timer =
    generic_timer_detail::timer_regs<generic_timer_kind::secure_el1_physical, sysreg_raw::cntp_ctl,
                                     sysreg_raw::cntp_cval, false, false>;
/** @brief The virtual timer (`CNTV`, PPI 27), against `CNTVCT`. */
using el1_virtual_timer = generic_timer_detail::timer_regs<generic_timer_kind::el1_virtual, sysreg_raw::cntv_ctl,
                                                           sysreg_raw::cntv_cval, true, false>;
/** @brief The Hyp (EL2) physical timer (`CNTHP`, PPI 26). */
using el2_physical_timer = generic_timer_detail::timer_regs<generic_timer_kind::el2_physical, sysreg_raw::cnthp_ctl,
                                                            sysreg_raw::cnthp_cval, false, true>;

/** @brief `CNTPCT`. From Non-secure PL1 only if Hyp allows (`CNTHCTL.PL1PCTEN`). */
using physical_counter = generic_timer_detail::counter_regs<false>;
/** @brief `CNTVCT`: the physical count minus `CNTVOFF`. */
using virtual_counter = generic_timer_detail::counter_regs<true>;

/** @brief The controls (`CNTFRQ`, `CNTHCTL`, `CNTVOFF`, `CNTKCTL`) in the current mode. AArch32 has no `SCR.ST`:
 * `set_secure_el1_access` is `error::unsupported_operation`. */
struct generic_timer_control_regs {
  static constexpr bool has_secure_el1_control = false;

  /** Hyp mode is EL2 and Monitor mode EL3; the other PL1 modes' level depends on the world: unknown (0). */
  [[nodiscard]] unsigned level() const noexcept {
    const std::uint32_t m = generic_timer_detail::mode();
    return m == generic_timer_detail::mode_hyp ? 2u : m == generic_timer_detail::mode_monitor ? 3u : 0u;
  }
  [[nodiscard]] std::uint64_t cntfrq() const noexcept { return sysreg_raw::cntfrq::read().raw; }
  void set_cntfrq(std::uint64_t v) const noexcept {
    RELOCO_UNSAFE("a timer register only schedules interrupts: no memory changes value") {
      sysreg_raw::cntfrq{static_cast<std::uint32_t>(v)}.write();
    }
    generic_timer_detail::isb();
  }
  [[nodiscard]] std::uint64_t scr() const noexcept { return sysreg_raw::scr::read().raw; }
  RELOCO_UNSAFE("the secure configuration decides which world owns memory: the caller keeps every live borrow inside "
                "the world it switches to")
  void set_scr(std::uint64_t v) const noexcept { sysreg_raw::scr{static_cast<std::uint32_t>(v)}.write(); }
  [[nodiscard]] std::uint64_t cnthctl() const noexcept { return sysreg_raw::cnthctl::read().raw; }
  void set_cnthctl(std::uint64_t v) const noexcept {
    RELOCO_UNSAFE("a timer register only schedules interrupts: no memory changes value") {
      sysreg_raw::cnthctl{static_cast<std::uint32_t>(v)}.write();
    }
    generic_timer_detail::isb();
  }
  [[nodiscard]] bool e2h() const noexcept { return false; }
  [[nodiscard]] std::uint64_t cntvoff() const noexcept { return sysreg_raw::cntvoff::read().raw; }
  void set_cntvoff(std::uint64_t v) const noexcept {
    RELOCO_UNSAFE("a timer register only schedules interrupts: no memory changes value") {
      sysreg_raw::cntvoff{v}.write();
    }
    generic_timer_detail::isb();
  }
  [[nodiscard]] std::uint64_t cntkctl() const noexcept { return sysreg_raw::cntkctl::read().raw; }
  void set_cntkctl(std::uint64_t v) const noexcept {
    RELOCO_UNSAFE("a timer register only schedules interrupts: no memory changes value") {
      sysreg_raw::cntkctl{static_cast<std::uint32_t>(v)}.write();
    }
    generic_timer_detail::isb();
  }
};

} // namespace structo::arch::arm

#endif // defined(__arm__) && !defined(__aarch64__)
