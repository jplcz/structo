// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file io_platform.hpp
 * @brief The board as `reloco::io` sees it, for the components that run on a reactor (`RELOCO_IO_PLATFORM_HEADER`).
 */

#include "platform.hpp"

#include <reloco/instant.hpp>
#include <structo/io/bare_metal_platform.hpp>

#include <cstdint>

struct board_os {
  using irq_flags = std::uint64_t;
  static reloco::instant now() noexcept {
    return reloco::instant() + reloco::duration::from_millis(platform::counter() / (platform::frequency() / 1000));
  }
  static irq_flags save_irqs() noexcept {
    irq_flags f = 0;
    asm volatile("mrs %0, daif; msr daifset, #3" : "=r"(f)::"memory");
    return f;
  }
  static void restore_irqs(irq_flags f) noexcept { asm volatile("msr daif, %0" ::"r"(f) : "memory"); }
  static void wait_for_interrupt() noexcept { asm volatile("wfi"); }
};
