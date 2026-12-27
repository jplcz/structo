// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file debug_regs.hpp
 * @brief The x86 debug registers: four breakpoints or watchpoints of a kernel that debugs itself. `debug_registers`
 * has the functions that a target of `structo::debug::gdb_stub` needs for them; single steps need none.
 */

#include "../../debug/gdb_arch.hpp"

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::x86 {

/** @brief Whether the registers can hold @p p: 1, 2, 4 or, in 64-bit mode, 8 aligned bytes. They cannot watch reads
 * alone. */
[[nodiscard]] constexpr bool debug_point_fits(const structo::debug::hardware_point &p) noexcept {
  if (p.kind == structo::debug::point_kind::execute)
    return true;
  return p.kind != structo::debug::point_kind::read &&
         (p.size == 1 || p.size == 2 || p.size == 4 || (p.size == 8 && sizeof(void *) == 8)) && p.address % p.size == 0;
}

/** @brief The part of DR7 that is for @p p in register @p n. */
[[nodiscard]] constexpr std::uint32_t debug_control(const structo::debug::hardware_point &p, unsigned n) noexcept {
  const std::uint32_t type = p.kind == structo::debug::point_kind::execute ? 0
                             : p.kind == structo::debug::point_kind::write ? 1
                                                                           : 3;
  const std::uint32_t length = type == 0 || p.size == 1 ? 0 : p.size == 2 ? 1 : p.size == 4 ? 3 : 2;
  return (std::uint32_t{2} << (2 * n)) | ((type | (length << 2)) << (16 + 4 * n));
}

/** @brief What a debug exception (#DB) is for, by DR6, DR7 and DR0 to DR3. */
[[nodiscard]] constexpr structo::debug::stop_reason
debug_reason(std::uint32_t dr6, std::uint32_t dr7, const reloco::array<std::uint64_t, 4> &addresses) noexcept {
  using structo::debug::stop_kind;
  for (unsigned n = 0; n < 4; ++n)
    if ((dr6 >> n & 1) != 0 && (dr7 >> (2 * n) & 3) != 0)
      return {(dr7 >> (16 + 4 * n) & 3) == 0 ? stop_kind::hardware_breakpoint : stop_kind::watchpoint,
              structo::debug::gdb_signal::trap, addresses[n]};
  return {stop_kind::step, structo::debug::gdb_signal::trap, 0};
}

#if defined(__i386__) || defined(__x86_64__)

/** @brief The debug registers of the CPU this runs on. */
struct debug_registers {
  [[nodiscard]] std::size_t hardware_slots(structo::debug::point_kind) const noexcept { return 4; }
  [[nodiscard]] bool accepts(const structo::debug::hardware_point &p) const noexcept { return debug_point_fits(p); }

  /** @brief These points, at most four, and no others. */
  void load_points(reloco::span<const structo::debug::hardware_point> points) const noexcept {
    RELOCO_UNSAFE("debug registers only raise exceptions: no memory changes value") {
      asm volatile("mov %0, %%dr7" ::"r"(std::uintptr_t{0}));
      std::uint32_t control = 0;
      for (unsigned n = 0; n < 4 && n < points.size(); ++n) {
        const auto address = static_cast<std::uintptr_t>(points[n].address);
        switch (n) {
        case 0:
          asm volatile("mov %0, %%dr0" ::"r"(address));
          break;
        case 1:
          asm volatile("mov %0, %%dr1" ::"r"(address));
          break;
        case 2:
          asm volatile("mov %0, %%dr2" ::"r"(address));
          break;
        default:
          asm volatile("mov %0, %%dr3" ::"r"(address));
          break;
        }
        control |= debug_control(points[n], n);
      }
      if (control != 0)
        asm volatile("mov %0, %%dr7" ::"r"(static_cast<std::uintptr_t>(control)));
    }
  }

  /** @brief In the handler of #DB: what it is for. Clears DR6. */
  [[nodiscard]] structo::debug::stop_reason take_reason() const noexcept {
    std::uintptr_t dr6 = 0;
    std::uintptr_t dr7 = 0;
    reloco::array<std::uintptr_t, 4> at{};
    RELOCO_UNSAFE("copies the registers out; DR6 only records what has happened") {
      asm volatile("mov %%dr6, %0" : "=r"(dr6));
      asm volatile("mov %%dr7, %0" : "=r"(dr7));
      asm volatile("mov %%dr0, %0" : "=r"(at[0]));
      asm volatile("mov %%dr1, %0" : "=r"(at[1]));
      asm volatile("mov %%dr2, %0" : "=r"(at[2]));
      asm volatile("mov %%dr3, %0" : "=r"(at[3]));
      asm volatile("mov %0, %%dr6" ::"r"(std::uintptr_t{0xFFFF'0FF0}));
    }
    return debug_reason(static_cast<std::uint32_t>(dr6), static_cast<std::uint32_t>(dr7), {at[0], at[1], at[2], at[3]});
  }
};

#endif // defined(__i386__) || defined(__x86_64__)

} // namespace structo::arch::x86
