// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3_cpu_interface.hpp
 * @brief `structo::arch::arm64::gicv3_cpu_interface`: the GICv3 system-register CPU interface (`ICC_*_EL1/EL2/EL3`)
 * of an AArch64 CPU, as the `CpuInterface` policy of `structo::arch::arm::gicv3`. The exception level is read from
 * `CurrentEL`, the CPU's affinity from `MPIDR_EL1`. See `arch/arm/gicv3.hpp` for the policy's members.
 *
 * Defined only when compiling for AArch64 (like `irq_guard.hpp`): AArch32 has `arch/arm/gicv3_cpu_interface.hpp`,
 * and host tests drive `gicv3` with a model of the CPU interface.
 */

#include "../arm/gic_common.hpp"
#include "sysregs_generated.hpp"

#include <cstdint>
#include <reloco/lifetime.hpp>

#if defined(__aarch64__)

namespace structo::arch::arm64 {

class gicv3_cpu_interface {
public:
  using el = arm::gic::exception_level;

  [[nodiscard]] el exception_level() const noexcept {
    std::uint64_t current;
    asm volatile("mrs %0, CurrentEL" : "=r"(current));
    switch ((current >> 2) & 3) {
    case 3:
      return el::el3;
    case 2:
      return el::el2;
    default:
      return el::el1;
    }
  }
  [[nodiscard]] std::uint64_t mpidr() const noexcept {
    std::uint64_t value;
    asm volatile("mrs %0, mpidr_el1" : "=r"(value));
    return value;
  }

  [[nodiscard]] std::uint64_t read_sre(el level) const noexcept {
    switch (level) {
    case el::el3:
      return sysreg_raw::icc_sre_el3::read().raw;
    case el::el2:
      return sysreg_raw::icc_sre_el2::read().raw;
    case el::el1:
      break;
    }
    return sysreg_raw::icc_sre_el1::read().raw;
  }
  void write_sre(el level, std::uint64_t value) noexcept {
    switch (level) {
    case el::el3:
      RELOCO_UNSAFE("a GIC CPU-interface register only routes interrupts: no memory changes value") {
        sysreg_raw::icc_sre_el3{value}.write();
      }
      return;
    case el::el2:
      RELOCO_UNSAFE("a GIC CPU-interface register only routes interrupts: no memory changes value") {
        sysreg_raw::icc_sre_el2{value}.write();
      }
      return;
    case el::el1:
      break;
    }
    RELOCO_UNSAFE("a GIC CPU-interface register only routes interrupts: no memory changes value") {
      sysreg_raw::icc_sre_el1{value}.write();
    }
  }

  void write_pmr(std::uint32_t value) noexcept { sysreg_raw::icc_pmr_el1{value}.write(); }
  [[nodiscard]] std::uint64_t read_ctlr() const noexcept { return sysreg_raw::icc_ctlr_el1::read().raw; }
  void write_ctlr(std::uint64_t value) noexcept { sysreg_raw::icc_ctlr_el1{value}.write(); }
  [[nodiscard]] std::uint64_t read_ctlr_el3() const noexcept { return sysreg_raw::icc_ctlr_el3::read().raw; }
  void write_ctlr_el3(std::uint64_t value) noexcept { sysreg_raw::icc_ctlr_el3{value}.write(); }
  void write_igrpen0(std::uint32_t value) noexcept { sysreg_raw::icc_igrpen0_el1{value}.write(); }
  void write_igrpen1(std::uint32_t value) noexcept { sysreg_raw::icc_igrpen1_el1{value}.write(); }
  [[nodiscard]] std::uint64_t read_igrpen1_el3() const noexcept { return sysreg_raw::icc_igrpen1_el3::read().raw; }
  void write_igrpen1_el3(std::uint64_t value) noexcept { sysreg_raw::icc_igrpen1_el3{value}.write(); }

  [[nodiscard]] std::uint32_t read_iar0() noexcept { return acquire(sysreg_raw::icc_iar0_el1::read().raw); }
  [[nodiscard]] std::uint32_t read_iar1() noexcept { return acquire(sysreg_raw::icc_iar1_el1::read().raw); }
  void write_eoir0(std::uint32_t value) noexcept { sysreg_raw::icc_eoir0_el1{value}.write(); }
  void write_eoir1(std::uint32_t value) noexcept { sysreg_raw::icc_eoir1_el1{value}.write(); }
  void write_dir(std::uint32_t value) noexcept { sysreg_raw::icc_dir_el1{value}.write(); }

  void write_sgi0r(std::uint64_t value) noexcept { sysreg_raw::icc_sgi0r_el1{value}.write(); }
  void write_sgi1r(std::uint64_t value) noexcept { sysreg_raw::icc_sgi1_r_el1{value}.write(); }
  void write_asgi1r(std::uint64_t value) noexcept { sysreg_raw::icc_asgi1r_el1{value}.write(); }

private:
  /** The acknowledge read must not move after the handler's memory accesses. */
  static std::uint32_t acquire(std::uint64_t value) noexcept {
    asm volatile("" ::: "memory");
    return static_cast<std::uint32_t>(value & arm::gic::icc::iar_intid_mask);
  }
};

} // namespace structo::arch::arm64

#endif // defined(__aarch64__)
