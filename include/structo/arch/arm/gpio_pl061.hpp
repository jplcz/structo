// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gpio_pl061.hpp
 * @brief `structo::arch::arm::pl061_regs`: register map of the Arm PrimeCell PL061 8-bit GPIO, shared by drivers and
 * the `structo::sim::gpio_pl061` model. See docs/sim_gpio.md.
 */

#include <cstdint>

namespace structo::arch::arm::pl061_regs {

inline constexpr std::uint32_t data = 0x000;     ///< 0x000..0x3FC: address bits [9:2] mask the bits touched.
inline constexpr std::uint32_t data_window = 0x400;
inline constexpr std::uint32_t dir = 0x400;      ///< 1 = output.
inline constexpr std::uint32_t is = 0x404;       ///< 1 = level sensitive, 0 = edge.
inline constexpr std::uint32_t ibe = 0x408;      ///< 1 = both edges (edge mode).
inline constexpr std::uint32_t iev = 0x40C;      ///< 1 = rising edge / high level, 0 = falling / low.
inline constexpr std::uint32_t ie = 0x410;       ///< Interrupt mask.
inline constexpr std::uint32_t ris = 0x414;      ///< Raw interrupt status.
inline constexpr std::uint32_t mis = 0x418;      ///< Masked interrupt status.
inline constexpr std::uint32_t ic = 0x41C;       ///< Write 1 clears edge interrupts.
inline constexpr std::uint32_t afsel = 0x420;    ///< 1 = pin owned by the alternate function.
inline constexpr std::uint32_t periph_id0 = 0xFE0;
inline constexpr std::uint32_t cell_id0 = 0xFF0;

/** @brief `UARTDATA`-style masked offset: the DATA address that touches only the pins in @p pin_mask. */
[[nodiscard]] constexpr std::uint32_t data_offset(std::uint32_t pin_mask) noexcept { return (pin_mask & 0xffu) << 2; }

} // namespace structo::arch::arm::pl061_regs
