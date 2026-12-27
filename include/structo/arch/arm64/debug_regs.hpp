// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file debug_regs.hpp
 * @brief The AArch64 debug registers as seen from EL1: single steps, breakpoints and watchpoints of a kernel that
 * debugs itself. `debug_registers` has the functions that a target of `structo::debug::gdb_stub` needs for them.
 *
 * `begin()` once on every CPU. Exception handlers keep PSTATE.D set, as the CPU does on entry: then neither the
 * debugger nor an interrupt handler is stepped or stopped. Code to be debugged runs with PSTATE.D clear.
 */

#include "../../debug/gdb_arch.hpp"
#include "sysregs_generated.hpp"

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::arm64 {

namespace debug_detail {
inline constexpr std::uint64_t mdscr_ss = 1u << 0;
inline constexpr std::uint64_t mdscr_kde = 1u << 13; ///< Also for exceptions within EL1.
inline constexpr std::uint64_t mdscr_mde = 1u << 15; ///< Breakpoints and watchpoints.

/** @brief The bytes of the doubleword at `address & ~7` that a watchpoint covers. */
[[nodiscard]] constexpr std::uint64_t byte_select(std::uint64_t address, std::size_t size) noexcept {
  return (((std::uint64_t{1} << size) - 1) << (address & 7)) & 0xFF;
}
/** @brief DBGWCR for a point, for EL1 and EL0. */
[[nodiscard]] constexpr std::uint64_t watch_control(const structo::debug::hardware_point &p) noexcept {
  const std::uint64_t access = p.kind == structo::debug::point_kind::read    ? 1
                               : p.kind == structo::debug::point_kind::write ? 2
                                                                             : 3;
  return (byte_select(p.address, p.size) << 5) | (access << 3) | (3u << 1) | 1;
}
/** @brief DBGBCR of a breakpoint on one instruction, for EL1 and EL0. */
inline constexpr std::uint64_t break_control = (0xFu << 5) | (3u << 1) | 1;
} // namespace debug_detail

/** @brief Whether the registers can hold @p p: an instruction, or up to 8 bytes within an aligned 8. */
[[nodiscard]] constexpr bool debug_point_fits(const structo::debug::hardware_point &p) noexcept {
  if (p.kind == structo::debug::point_kind::execute)
    return (p.address & 3) == 0;
  return p.size != 0 && p.size <= 8 && (p.address & 7) + p.size <= 8;
}

#if defined(__aarch64__)

namespace debug_detail {
#define STRUCTO_ARM64_DEBUG_CASE(kind, n)                                                                              \
  case n:                                                                                                              \
    asm volatile("msr dbg" kind "vr" #n "_el1, %0; msr dbg" kind "cr" #n "_el1, %1" ::"r"(address), "r"(control)       \
                 : "memory");                                                                                          \
    break;
#define STRUCTO_ARM64_DEBUG_CASES(kind)                                                                                \
  STRUCTO_ARM64_DEBUG_CASE(kind, 0)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 1)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 2)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 3)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 4)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 5)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 6)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 7)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 8)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 9)                                                                                    \
  STRUCTO_ARM64_DEBUG_CASE(kind, 10)                                                                                   \
  STRUCTO_ARM64_DEBUG_CASE(kind, 11)                                                                                   \
  STRUCTO_ARM64_DEBUG_CASE(kind, 12)                                                                                   \
  STRUCTO_ARM64_DEBUG_CASE(kind, 13)                                                                                   \
  STRUCTO_ARM64_DEBUG_CASE(kind, 14)                                                                                   \
  STRUCTO_ARM64_DEBUG_CASE(kind, 15)

inline void write_breakpoint(std::size_t n, std::uint64_t address, std::uint64_t control) noexcept {
  RELOCO_UNSAFE("a breakpoint register only raises exceptions: no memory changes value") {
    switch (n) {
      STRUCTO_ARM64_DEBUG_CASES("b")
    default:
      break;
    }
  }
}
inline void write_watchpoint(std::size_t n, std::uint64_t address, std::uint64_t control) noexcept {
  RELOCO_UNSAFE("a watchpoint register only raises exceptions: no memory changes value") {
    switch (n) {
      STRUCTO_ARM64_DEBUG_CASES("w")
    default:
      break;
    }
  }
}
#undef STRUCTO_ARM64_DEBUG_CASES
#undef STRUCTO_ARM64_DEBUG_CASE

[[nodiscard]] inline std::uint64_t features() noexcept {
  std::uint64_t v = 0;
  RELOCO_UNSAFE("reading a system register only copies its value out") {
    asm volatile("mrs %0, id_aa64dfr0_el1" : "=r"(v));
  }
  return v;
}
inline void set_mdscr(std::uint64_t clear, std::uint64_t set) noexcept {
  RELOCO_UNSAFE("MDSCR_EL1 only decides which debug exceptions are raised: no memory changes value") {
    sysreg_raw::mdscr_el1{(sysreg_raw::mdscr_el1::read().raw & ~clear) | set}.write();
    asm volatile("isb" ::: "memory");
  }
}
} // namespace debug_detail

/** @brief The debug registers of the CPU this runs on. */
struct debug_registers {
  /** @brief Clears them all and turns debug exceptions within EL1 on. */
  void begin() const noexcept {
    RELOCO_UNSAFE("the OS lock only guards the debug registers") {
      asm volatile("msr oslar_el1, xzr; isb" ::: "memory");
    }
    load_points({});
    debug_detail::set_mdscr(debug_detail::mdscr_ss, debug_detail::mdscr_kde | debug_detail::mdscr_mde);
  }
  void set_stepping(bool on) const noexcept {
    debug_detail::set_mdscr(debug_detail::mdscr_ss, on ? debug_detail::mdscr_ss : 0);
  }
  [[nodiscard]] std::size_t hardware_slots(structo::debug::point_kind kind) const noexcept {
    const unsigned shift = kind == structo::debug::point_kind::execute ? 12 : 20;
    return static_cast<std::size_t>((debug_detail::features() >> shift) & 0xF) + 1;
  }
  [[nodiscard]] bool accepts(const structo::debug::hardware_point &p) const noexcept { return debug_point_fits(p); }
  /** @brief These points and no others. */
  void load_points(reloco::span<const structo::debug::hardware_point> points) const noexcept {
    const std::size_t breaks = hardware_slots(structo::debug::point_kind::execute);
    const std::size_t watches = hardware_slots(structo::debug::point_kind::write);
    std::size_t b = 0;
    std::size_t w = 0;
    for (const structo::debug::hardware_point &p : points) {
      if (p.kind == structo::debug::point_kind::execute) {
        if (b < breaks)
          debug_detail::write_breakpoint(b++, p.address, debug_detail::break_control);
      } else if (w < watches) {
        debug_detail::write_watchpoint(w++, p.address & ~std::uint64_t{7}, debug_detail::watch_control(p));
      }
    }
    while (b < breaks)
      debug_detail::write_breakpoint(b++, 0, 0);
    while (w < watches)
      debug_detail::write_watchpoint(w++, 0, 0);
    RELOCO_UNSAFE("only a barrier") { asm volatile("isb" ::: "memory"); }
  }
};

#endif // defined(__aarch64__)

} // namespace structo::arch::arm64
