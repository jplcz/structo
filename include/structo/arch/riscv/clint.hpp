// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file clint.hpp
 * @brief `structo::arch::riscv::clint`: the SiFive Core Local Interruptor (`sifive,clint0`, `riscv,clint0`), which
 * the ACLINT specification splits into separate devices: an MSWI (`msip` per hart at 0x0) and an MTIMER
 * (`mtimecmp` per hart at 0x4000, `mtime` at 0xBFF8). This composes `aclint.hpp`'s two drivers at those offsets:
 *
 * @code
 * namespace riscv = structo::arch::riscv;
 * // QEMU virt (default, aclint=off): a CLINT at 0x0200'0000.
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x0200'0000), 0x1'0000);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static riscv::clint<> clint(regs, 0);
 * (void)clint.timer.try_init({10'000'000}, {harts, slots});
 * (void)clint.ipi.try_init({4}, {ipi_lines, harts, pending});
 * structo::hw::timer_ref timer(clint.timer);
 * structo::hw::irqc_ref ipis(clint.ipi);
 * @endcode
 *
 * The CLINT has no supervisor-level software interrupt: supervisor IPIs go through SBI, an SSWI or an IMSIC.
 */

#include "aclint.hpp"

namespace structo::arch::riscv {

/** @brief A SiFive CLINT at @p base of an I/O space: its machine software interrupts and machine timer. */
template <typename Sync = irq::native_sync, typename Hart = irq::single_hart> struct clint {
  clint(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t base) noexcept
      : ipi(regs, base + aclint_regs::clint_msip), timer(regs, aclint_mtimer_layout::clint(base)) {}

  aclint_mswi<Sync, Hart> ipi;
  aclint_mtimer<Hart> timer;
};

} // namespace structo::arch::riscv
