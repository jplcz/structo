// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3_cpu_interface.hpp
 * @brief `structo::arch::arm::gicv3_cpu_interface`: the GICv3 system-register CPU interface of an AArch32 CPU
 * (`ICC_*` through `MRC`/`MCR`/`MCRR` on CP15; the Monitor registers `ICC_MSRE`, `ICC_MCTLR`, `ICC_MGRPEN1`; the Hyp
 * register `ICC_HSRE`), as the `CpuInterface` policy of `structo::arch::arm::gicv3`. See `gicv3.hpp` for the
 * policy's members.
 *
 * The exception level comes from the CPU mode: Monitor mode is EL3 and Hyp mode EL2. Whether the other Secure PL1
 * modes are EL3 depends on the system: they are when EL3 itself is AArch32 (QEMU's `virt` board with `secure=on`
 * under `qemu-system-arm`, a 32-bit TrustZone monitor), and EL1 under an AArch64 EL3 (a 32-bit TEE). The
 * constructor takes that answer; it only matters for code running in the Secure world.
 *
 * Defined only when compiling for AArch32, like `irq_guard.hpp`.
 */

#include "gic_common.hpp"
#include "sysregs_generated.hpp"

#include <cstdint>
#include <reloco/lifetime.hpp>

#if defined(__arm__) && !defined(__aarch64__)

namespace structo::arch::arm {

class gicv3_cpu_interface {
public:
  using el = gic::exception_level;

  /** @param secure_pl1_is_el3 Whether this CPU's Secure PL1 modes are EL3 (EL3 is AArch32). */
  constexpr explicit gicv3_cpu_interface(bool secure_pl1_is_el3 = false) noexcept
      : secure_pl1_is_el3_(secure_pl1_is_el3) {}

  [[nodiscard]] el exception_level() const noexcept {
    std::uint32_t cpsr;
    asm volatile("mrs %0, cpsr" : "=r"(cpsr));
    switch (cpsr & 0x1F) {
    case 0x16: // Monitor
      return el::el3;
    case 0x1A: // Hyp
      return el::el2;
    case 0x10: // User
      return el::el1;
    default:
      return secure_pl1_is_el3_ && secure() ? el::el3 : el::el1;
    }
  }
  [[nodiscard]] std::uint64_t mpidr() const noexcept { return sysreg_raw::mpidr::read().raw; }

  [[nodiscard]] std::uint64_t read_sre(el level) const noexcept {
    switch (level) {
    case el::el3:
      return sysreg_raw::icc_msre::read().raw;
    case el::el2:
      return sysreg_raw::icc_hsre::read().raw;
    case el::el1:
      break;
    }
    return sysreg_raw::icc_sre::read().raw;
  }
  void write_sre(el level, std::uint64_t value) noexcept {
    barrier();
    switch (level) {
    case el::el3:
      RELOCO_UNSAFE("a GIC CPU-interface register only routes interrupts: no memory changes value") {
        sysreg_raw::icc_msre{static_cast<std::uint32_t>(value)}.write();
      }
      break;
    case el::el2:
      RELOCO_UNSAFE("a GIC CPU-interface register only routes interrupts: no memory changes value") {
        sysreg_raw::icc_hsre{static_cast<std::uint32_t>(value)}.write();
      }
      break;
    case el::el1:
      RELOCO_UNSAFE("a GIC CPU-interface register only routes interrupts: no memory changes value") {
        sysreg_raw::icc_sre{static_cast<std::uint32_t>(value)}.write();
      }
      break;
    }
  }

  void write_pmr(std::uint32_t value) noexcept { write(sysreg_raw::icc_pmr{value}); }
  [[nodiscard]] std::uint64_t read_ctlr() const noexcept { return sysreg_raw::icc_ctlr::read().raw; }
  void write_ctlr(std::uint64_t value) noexcept { write(sysreg_raw::icc_ctlr{static_cast<std::uint32_t>(value)}); }
  [[nodiscard]] std::uint64_t read_ctlr_el3() const noexcept { return sysreg_raw::icc_mctlr::read().raw; }
  void write_ctlr_el3(std::uint64_t value) noexcept { write(sysreg_raw::icc_mctlr{static_cast<std::uint32_t>(value)}); }
  void write_igrpen0(std::uint32_t value) noexcept { write(sysreg_raw::icc_igrpen0{value}); }
  void write_igrpen1(std::uint32_t value) noexcept { write(sysreg_raw::icc_igrpen1{value}); }
  [[nodiscard]] std::uint64_t read_igrpen1_el3() const noexcept { return sysreg_raw::icc_mgrpen1::read().raw; }
  void write_igrpen1_el3(std::uint64_t value) noexcept {
    write(sysreg_raw::icc_mgrpen1{static_cast<std::uint32_t>(value)});
  }

  [[nodiscard]] std::uint32_t read_iar0() noexcept { return acquire(sysreg_raw::icc_iar0::read().raw); }
  [[nodiscard]] std::uint32_t read_iar1() noexcept { return acquire(sysreg_raw::icc_iar1::read().raw); }
  void write_eoir0(std::uint32_t value) noexcept { write(sysreg_raw::icc_eoir0{value}); }
  void write_eoir1(std::uint32_t value) noexcept { write(sysreg_raw::icc_eoir1{value}); }
  void write_dir(std::uint32_t value) noexcept { write(sysreg_raw::icc_dir{value}); }

  void write_sgi0r(std::uint64_t value) noexcept { write(sysreg_raw::icc_sgi0r{value}); }
  void write_sgi1r(std::uint64_t value) noexcept { write(sysreg_raw::icc_sgi1r{value}); }
  void write_asgi1r(std::uint64_t value) noexcept { write(sysreg_raw::icc_asgi1r{value}); }

private:
  /** The generated AArch32 writes carry no "memory" clobber: earlier memory accesses (a handler's) must not move
   * after them. */
  static void barrier() noexcept { asm volatile("" ::: "memory"); }
  template <typename Reg> static void write(Reg reg) noexcept {
    barrier();
    RELOCO_UNSAFE("a GIC CPU-interface register only routes interrupts: no memory changes value") { reg.write(); }
  }
  static std::uint32_t acquire(std::uint32_t value) noexcept {
    barrier();
    return value & static_cast<std::uint32_t>(gic::icc::iar_intid_mask);
  }

  /** Whether the CPU is in Secure state: `SCR.NS` reads only from Secure PL1 (and Monitor mode); from Non-secure
   * PL1 it is UNDEFINED, so the question is asked only when the caller says Secure PL1 may be EL3, which a
   * Non-secure caller does not. */
  [[nodiscard]] static bool secure() noexcept {
    std::uint32_t scr;
    asm volatile("mrc p15, 0, %0, c1, c1, 0" : "=r"(scr));
    return (scr & 1u) == 0;
  }

  bool secure_pl1_is_el3_;
};

} // namespace structo::arch::arm

#endif // defined(__arm__) && !defined(__aarch64__)
