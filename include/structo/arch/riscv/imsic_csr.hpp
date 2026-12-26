// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file imsic_csr.hpp
 * @brief `structo::arch::riscv::imsic_csr<Level>`: the CSRs through which a hart reaches its own IMSIC interrupt
 * file, as `imsic`'s `CsrInterface` policy: `miselect`/`mireg`/`mtopei` at machine level, `siselect`/`sireg`/
 * `stopei` at supervisor level (Smaia/Ssaia).
 *
 * Every indirect access saves and restores `*iselect`, so an interrupt handler touching the interrupt file cannot
 * corrupt a select-then-access sequence it interrupted. Only for RISC-V targets; host tests use a model with the
 * same members (see `tests/test_riscv_irq.cpp`).
 */

#include "irq_common.hpp"

#include <cstdint>

#if defined(__riscv)

namespace structo::arch::riscv {

/** @brief The interrupt file CSRs of the calling hart at @p Level (see the @file docs). */
template <irq::privilege Level> class imsic_csr {
public:
  /** Bits per `eip`/`eie` register: on RV64 only the even-numbered ones exist, 64 bits each. */
  static constexpr unsigned xlen = __riscv_xlen;
  static constexpr irq::privilege level = Level;

  [[nodiscard]] std::uint64_t read(std::uint32_t sel) const noexcept {
    const unsigned long old = select(sel);
    unsigned long v;
    if constexpr (Level == irq::privilege::machine)
      asm volatile("csrr %0, 0x351" : "=r"(v)::"memory");
    else
      asm volatile("csrr %0, 0x151" : "=r"(v)::"memory");
    deselect(old);
    return v;
  }
  void write(std::uint32_t sel, std::uint64_t value) const noexcept {
    const unsigned long old = select(sel);
    const unsigned long v = static_cast<unsigned long>(value);
    if constexpr (Level == irq::privilege::machine)
      asm volatile("csrw 0x351, %0" ::"r"(v) : "memory");
    else
      asm volatile("csrw 0x151, %0" ::"r"(v) : "memory");
    deselect(old);
  }
  /** Sets the bits of @p mask in the selected register (`csrs`: no read-modify-write race with the hart). */
  void set(std::uint32_t sel, std::uint64_t mask) const noexcept {
    const unsigned long old = select(sel);
    const unsigned long v = static_cast<unsigned long>(mask);
    if constexpr (Level == irq::privilege::machine)
      asm volatile("csrs 0x351, %0" ::"r"(v) : "memory");
    else
      asm volatile("csrs 0x151, %0" ::"r"(v) : "memory");
    deselect(old);
  }
  void clear(std::uint32_t sel, std::uint64_t mask) const noexcept {
    const unsigned long old = select(sel);
    const unsigned long v = static_cast<unsigned long>(mask);
    if constexpr (Level == irq::privilege::machine)
      asm volatile("csrc 0x351, %0" ::"r"(v) : "memory");
    else
      asm volatile("csrc 0x151, %0" ::"r"(v) : "memory");
    deselect(old);
  }
  /** Claims the highest-priority pending and enabled interrupt (`*topei` swapped with 0): the identity in [26:16],
   * 0 if none. */
  [[nodiscard]] std::uint32_t claim() const noexcept {
    unsigned long v;
    if constexpr (Level == irq::privilege::machine)
      asm volatile("csrrw %0, 0x35c, zero" : "=r"(v)::"memory");
    else
      asm volatile("csrrw %0, 0x15c, zero" : "=r"(v)::"memory");
    return static_cast<std::uint32_t>(v);
  }

private:
  static unsigned long select(std::uint32_t sel) noexcept {
    unsigned long old;
    const unsigned long s = sel;
    if constexpr (Level == irq::privilege::machine)
      asm volatile("csrrw %0, 0x350, %1" : "=r"(old) : "r"(s) : "memory");
    else
      asm volatile("csrrw %0, 0x150, %1" : "=r"(old) : "r"(s) : "memory");
    return old;
  }
  static void deselect(unsigned long old) noexcept {
    if constexpr (Level == irq::privilege::machine)
      asm volatile("csrw 0x350, %0" ::"r"(old) : "memory");
    else
      asm volatile("csrw 0x150, %0" ::"r"(old) : "memory");
  }
};

using machine_imsic_csr = imsic_csr<irq::privilege::machine>;
using supervisor_imsic_csr = imsic_csr<irq::privilege::supervisor>;

} // namespace structo::arch::riscv

#endif
