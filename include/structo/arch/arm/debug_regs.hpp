// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file debug_regs.hpp
 * @brief The AArch32 debug registers (CP14) as seen from PL1: breakpoints and watchpoints of a kernel that debugs
 * itself. `debug_registers` has the functions that a target of `structo::debug::gdb_stub` needs for them; single steps
 * need none.
 *
 * `begin()` once on every CPU. Many ARMv7 chips ignore the registers unless their external debug signals (DBGEN) allow
 * it: `begin` says whether they work. Exception handlers are not to use what is being watched.
 */

#include "../../debug/gdb_arch.hpp"

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::arm {

namespace debug_detail {
inline constexpr std::uint32_t dscr_monitor = 1u << 15; ///< MDBGen: debug events raise exceptions.

/** @brief DBGWCR for a point, for PL1 and PL0. */
[[nodiscard]] constexpr std::uint32_t watch_control(const structo::debug::hardware_point &p) noexcept {
  const std::uint32_t access = p.kind == structo::debug::point_kind::read    ? 1
                               : p.kind == structo::debug::point_kind::write ? 2
                                                                             : 3;
  const std::uint32_t bytes = (((1u << p.size) - 1) << (p.address & 3)) & 0xFF;
  return (bytes << 5) | (access << 3) | (3u << 1) | 1;
}
/** @brief DBGBCR of a breakpoint on one instruction, for PL1 and PL0. A size of 4 is A32; others are Thumb. */
[[nodiscard]] constexpr std::uint32_t break_control(const structo::debug::hardware_point &p) noexcept {
  const std::uint32_t bytes = p.size == 4 ? 0xF : 3u << (p.address & 2);
  return (bytes << 5) | (3u << 1) | 1;
}
} // namespace debug_detail

/** @brief Whether the registers can hold @p p: an instruction, up to 4 bytes within an aligned 4, or, if they select
 * @p doublewords, 8 aligned bytes. */
[[nodiscard]] constexpr bool debug_point_fits(const structo::debug::hardware_point &p, bool doublewords) noexcept {
  if (p.kind == structo::debug::point_kind::execute)
    return p.address % (p.size == 4 ? 4 : 2) == 0;
  if (p.size == 8)
    return doublewords && p.address % 8 == 0;
  return p.size != 0 && (p.address & 3) + p.size <= 4;
}

#if defined(__arm__)

namespace debug_detail {
#define STRUCTO_ARM_DEBUG_CASE(n)                                                                                      \
  case n:                                                                                                              \
    if (watch)                                                                                                         \
      asm volatile("mcr p14, 0, %0, c0, c" #n ", 6; mcr p14, 0, %1, c0, c" #n ", 7" ::"r"(address), "r"(control)       \
                   : "memory");                                                                                        \
    else                                                                                                               \
      asm volatile("mcr p14, 0, %0, c0, c" #n ", 4; mcr p14, 0, %1, c0, c" #n ", 5" ::"r"(address), "r"(control)       \
                   : "memory");                                                                                        \
    break;

inline void write_point(bool watch, std::size_t n, std::uint32_t address, std::uint32_t control) noexcept {
  RELOCO_UNSAFE("a debug register only raises exceptions: no memory changes value") {
    switch (n) {
      STRUCTO_ARM_DEBUG_CASE(0)
      STRUCTO_ARM_DEBUG_CASE(1)
      STRUCTO_ARM_DEBUG_CASE(2)
      STRUCTO_ARM_DEBUG_CASE(3)
      STRUCTO_ARM_DEBUG_CASE(4)
      STRUCTO_ARM_DEBUG_CASE(5)
      STRUCTO_ARM_DEBUG_CASE(6)
      STRUCTO_ARM_DEBUG_CASE(7)
      STRUCTO_ARM_DEBUG_CASE(8)
      STRUCTO_ARM_DEBUG_CASE(9)
      STRUCTO_ARM_DEBUG_CASE(10)
      STRUCTO_ARM_DEBUG_CASE(11)
      STRUCTO_ARM_DEBUG_CASE(12)
      STRUCTO_ARM_DEBUG_CASE(13)
      STRUCTO_ARM_DEBUG_CASE(14)
      STRUCTO_ARM_DEBUG_CASE(15)
    default:
      break;
    }
  }
}
#undef STRUCTO_ARM_DEBUG_CASE

/** DBGDIDR: how many registers there are, and the version of the debug architecture. */
[[nodiscard]] inline std::uint32_t features() noexcept {
  std::uint32_t v = 0;
  RELOCO_UNSAFE("reading an identification register only copies its value out") {
    asm volatile("mrc p14, 0, %0, c0, c0, 0" : "=r"(v));
  }
  return v;
}
} // namespace debug_detail

/** @brief The debug registers of the CPU this runs on. */
struct debug_registers {
  /** @brief Clears them all and turns debug exceptions on. False if the CPU does not let software use them. */
  [[nodiscard]] bool begin() const noexcept {
    std::uint32_t control = 0;
    RELOCO_UNSAFE("the OS lock and DBGDSCR only guard and enable debug exceptions: no memory changes value") {
      std::uint32_t lock = 0;
      asm volatile("mrc p14, 0, %0, c1, c1, 4" : "=r"(lock)); // DBGOSLSR
      if ((lock & 0b1001) != 0)
        asm volatile("mcr p14, 0, %0, c1, c0, 4; isb" ::"r"(0u) : "memory"); // DBGOSLAR
      asm volatile("mrc p14, 0, %0, c0, c2, 2" : "=r"(control));             // DBGDSCRext
      asm volatile("mcr p14, 0, %0, c0, c2, 2; isb" ::"r"(control | debug_detail::dscr_monitor) : "memory");
      asm volatile("mrc p14, 0, %0, c0, c2, 2" : "=r"(control));
    }
    load_points({});
    return (control & debug_detail::dscr_monitor) != 0;
  }
  /** @brief DBGDSCR, for `gdb_arm::decode`. */
  [[nodiscard]] std::uint32_t status() const noexcept {
    std::uint32_t v = 0;
    RELOCO_UNSAFE("reading a status register only copies its value out") {
      asm volatile("mrc p14, 0, %0, c0, c1, 0" : "=r"(v)); // DBGDSCRint
    }
    return v;
  }
  [[nodiscard]] std::size_t hardware_slots(structo::debug::point_kind kind) const noexcept {
    const unsigned shift = kind == structo::debug::point_kind::execute ? 24 : 28;
    return ((debug_detail::features() >> shift) & 0xF) + 1;
  }
  [[nodiscard]] bool accepts(const structo::debug::hardware_point &p) const noexcept {
    return debug_point_fits(p, ((debug_detail::features() >> 16) & 0xF) >= 5); // since v7.1
  }
  /** @brief These points and no others. */
  void load_points(reloco::span<const structo::debug::hardware_point> points) const noexcept {
    const std::size_t breaks = hardware_slots(structo::debug::point_kind::execute);
    const std::size_t watches = hardware_slots(structo::debug::point_kind::write);
    std::size_t b = 0;
    std::size_t w = 0;
    for (const structo::debug::hardware_point &p : points) {
      const std::uint32_t word = static_cast<std::uint32_t>(p.address) & ~3u;
      if (p.kind == structo::debug::point_kind::execute) {
        if (b < breaks)
          debug_detail::write_point(false, b++, word, debug_detail::break_control(p));
      } else if (w < watches) {
        debug_detail::write_point(true, w++, word, debug_detail::watch_control(p));
      }
    }
    while (b < breaks)
      debug_detail::write_point(false, b++, 0, 0);
    while (w < watches)
      debug_detail::write_point(true, w++, 0, 0);
    RELOCO_UNSAFE("only a barrier") { asm volatile("isb" ::: "memory"); }
  }
};

#endif // defined(__arm__)

} // namespace structo::arch::arm
