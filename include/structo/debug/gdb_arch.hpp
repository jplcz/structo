// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gdb_arch.hpp
 * @brief What `gdb_stub.hpp` has to know of a CPU: how GDB numbers its registers, its breakpoint instruction, and how
 * to run a single instruction. `gdb_arm64`, `gdb_riscv<Word>`, `gdb_x86_64` and `gdb_i386`. Portable code: nothing here
 * touches the CPU.
 */

#include "cpu_frame.hpp"

#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace structo::debug {

namespace detail {
inline constexpr reloco::string_view hex_digits = "0123456789abcdef";
}

/** @brief Why a CPU stopped. */
enum class stop_kind : std::uint8_t {
  breakpoint,          ///< It ran a breakpoint instruction, a debugger's or one compiled in.
  step,                ///< It has run one instruction.
  hardware_breakpoint, ///< A debug register matched the program counter.
  watchpoint,          ///< A debug register matched `address`.
  interrupt,           ///< Somebody wants it to stop (Ctrl-C in GDB).
  fault,               ///< Anything else, with a signal that says what.
};

/** @brief The signal numbers GDB knows for what goes wrong in a kernel. */
namespace gdb_signal {
inline constexpr std::uint8_t interrupt = 2;
inline constexpr std::uint8_t illegal = 4;
inline constexpr std::uint8_t trap = 5;
inline constexpr std::uint8_t abort = 6;
inline constexpr std::uint8_t arithmetic = 8;
inline constexpr std::uint8_t bus = 10;
inline constexpr std::uint8_t segment = 11;
} // namespace gdb_signal

struct stop_reason {
  stop_kind kind = stop_kind::breakpoint;
  std::uint8_t signal = gdb_signal::trap;
  std::uint64_t address = 0; ///< Of a watchpoint or a fault.
};

enum class point_kind : std::uint8_t { execute = 1, write = 2, read = 3, access = 4 };

/** @brief A breakpoint or watchpoint that the CPU's debug registers look for. */
struct hardware_point {
  point_kind kind = point_kind::execute;
  std::uint8_t size = 0; ///< In bytes; 0: not used.
  std::uint64_t address = 0;
};

/** @brief Up to four places where the instruction after the current one may be. */
struct step_targets {
  reloco::array<std::uint64_t, 4> at{};
  std::size_t count = 0;
  constexpr void add(std::uint64_t a) noexcept {
    if (count < at.size())
      at[count++] = a;
  }
};

/** @brief AArch64 at any exception level. Steps with the CPU's software step feature (`arch/arm64/debug_regs.hpp`). */
struct gdb_arm64 {
  using frame_type = arm64_frame;
  static constexpr unsigned registers = 34; ///< x0 to x30, sp, pc, cpsr
  static constexpr unsigned sp_register = 31;
  static constexpr unsigned pc_register = 32;
  static constexpr bool software_step = false;
  static constexpr unsigned trap_advance = 0; ///< How far pc is behind a breakpoint instruction that has run.
  static constexpr reloco::array<std::uint8_t, 4> trap{0x00, 0x00, 0x20, 0xD4}; ///< brk #0
  static constexpr std::uint64_t debug_masked = 1u << 9;                        ///< PSTATE.D
  static constexpr std::uint64_t single_step = 1u << 21;                        ///< SPSR.SS

  [[nodiscard]] static constexpr std::size_t register_size(unsigned n) noexcept { return n == 33 ? 4 : 8; }
  [[nodiscard]] static constexpr std::uint64_t get(const frame_type &f, unsigned n) noexcept {
    return n < 31 ? f.x[n] : n == 31 ? f.sp : n == 32 ? f.pc : f.pstate;
  }
  static constexpr void set(frame_type &f, unsigned n, std::uint64_t v) noexcept {
    (n < 31 ? f.x[n] : n == 31 ? f.sp : n == 32 ? f.pc : f.pstate) = v;
  }
  [[nodiscard]] static constexpr std::size_t trap_size(std::size_t) noexcept { return 4; }
  /** @brief The length of the breakpoint instruction that @p code starts with, or 0: any `brk`. */
  [[nodiscard]] static constexpr std::size_t is_trap(reloco::span<const std::uint8_t> code) noexcept {
    return code.size() >= 4 && code[3] == 0xD4 && (code[2] & 0xE0) == 0x20 && (code[0] & 0x1F) == 0 ? 4 : 0;
  }
  /** @brief Makes the CPU stop after one instruction, together with the target's `set_stepping`. The result is for
   * `end_step`. */
  [[nodiscard]] static constexpr std::uint64_t begin_step(frame_type &f) noexcept {
    const std::uint64_t masked = f.pstate & debug_masked;
    f.pstate = (f.pstate & ~debug_masked) | single_step;
    return masked;
  }
  static constexpr void end_step(frame_type &f, std::uint64_t masked) noexcept {
    f.pstate = (f.pstate & ~single_step) | masked;
  }
  /** @brief What an exception with this ESR and FAR is to a debugger; nothing if it is not for one (a system call, an
   * interrupt). */
  [[nodiscard]] static constexpr reloco::optional<stop_reason> decode(std::uint64_t esr, std::uint64_t far) noexcept {
    switch ((esr >> 26) & 0x3F) {
    case 0x3C:
      return stop_reason{stop_kind::breakpoint, gdb_signal::trap, 0};
    case 0x32:
    case 0x33:
      return stop_reason{stop_kind::step, gdb_signal::trap, 0};
    case 0x30:
    case 0x31:
      return stop_reason{stop_kind::hardware_breakpoint, gdb_signal::trap, 0};
    case 0x34:
    case 0x35:
      return stop_reason{stop_kind::watchpoint, gdb_signal::trap, far};
    case 0x20:
    case 0x21:
    case 0x24:
    case 0x25:
      return stop_reason{stop_kind::fault, gdb_signal::segment, far};
    case 0x22:
    case 0x26:
    case 0x2F:
      return stop_reason{stop_kind::fault, gdb_signal::bus, far};
    case 0x00:
    case 0x0E:
      return stop_reason{stop_kind::fault, gdb_signal::illegal, 0};
    case 0x2C:
      return stop_reason{stop_kind::fault, gdb_signal::arithmetic, 0};
    default:
      return reloco::nullopt;
    }
  }
  [[nodiscard]] static constexpr reloco::string_view target_xml() noexcept {
    return R"(<?xml version="1.0"?><!DOCTYPE target SYSTEM "gdb-target.dtd"><target><architecture>aarch64</architecture>)"
           R"(<feature name="org.gnu.gdb.aarch64.core">)"
           R"(<reg name="x0" bitsize="64"/><reg name="x1" bitsize="64"/><reg name="x2" bitsize="64"/>)"
           R"(<reg name="x3" bitsize="64"/><reg name="x4" bitsize="64"/><reg name="x5" bitsize="64"/>)"
           R"(<reg name="x6" bitsize="64"/><reg name="x7" bitsize="64"/><reg name="x8" bitsize="64"/>)"
           R"(<reg name="x9" bitsize="64"/><reg name="x10" bitsize="64"/><reg name="x11" bitsize="64"/>)"
           R"(<reg name="x12" bitsize="64"/><reg name="x13" bitsize="64"/><reg name="x14" bitsize="64"/>)"
           R"(<reg name="x15" bitsize="64"/><reg name="x16" bitsize="64"/><reg name="x17" bitsize="64"/>)"
           R"(<reg name="x18" bitsize="64"/><reg name="x19" bitsize="64"/><reg name="x20" bitsize="64"/>)"
           R"(<reg name="x21" bitsize="64"/><reg name="x22" bitsize="64"/><reg name="x23" bitsize="64"/>)"
           R"(<reg name="x24" bitsize="64"/><reg name="x25" bitsize="64"/><reg name="x26" bitsize="64"/>)"
           R"(<reg name="x27" bitsize="64"/><reg name="x28" bitsize="64"/><reg name="x29" bitsize="64"/>)"
           R"(<reg name="x30" bitsize="64"/><reg name="sp" bitsize="64" type="data_ptr"/>)"
           R"(<reg name="pc" bitsize="64" type="code_ptr"/><reg name="cpsr" bitsize="32"/></feature></target>)";
  }
};

/** @brief RISC-V, 32 or 64 bits. It has no way to run one instruction, so the stub puts breakpoints where the next one
 * is. */
template <typename Word> struct gdb_riscv {
  using frame_type = riscv_frame<Word>;
  static constexpr unsigned registers = 33; ///< x0 to x31, pc
  static constexpr unsigned sp_register = 2;
  static constexpr unsigned pc_register = 32;
  static constexpr bool software_step = true;
  static constexpr unsigned trap_advance = 0;
  /** `ebreak`; the compressed one is another instruction. */
  static constexpr reloco::array<std::uint8_t, 4> trap{0x73, 0x00, 0x10, 0x00};
  static constexpr reloco::array<std::uint8_t, 2> compressed_trap{0x02, 0x90};

  [[nodiscard]] static constexpr std::size_t register_size(unsigned) noexcept { return sizeof(Word); }
  [[nodiscard]] static constexpr std::uint64_t get(const frame_type &f, unsigned n) noexcept {
    return n == 0 ? 0 : n < 32 ? f.x[n] : f.pc;
  }
  static constexpr void set(frame_type &f, unsigned n, std::uint64_t v) noexcept {
    (n < 32 ? f.x[n] : f.pc) = static_cast<Word>(v);
  }
  [[nodiscard]] static constexpr std::size_t trap_size(std::size_t kind) noexcept { return kind == 2 ? 2 : 4; }
  [[nodiscard]] static constexpr std::size_t is_trap(reloco::span<const std::uint8_t> code) noexcept {
    if (code.size() >= 2 && code[0] == 0x02 && code[1] == 0x90)
      return 2;
    return code.size() >= 4 && code[0] == 0x73 && code[1] == 0 && code[2] == 0x10 && code[3] == 0 ? 4 : 0;
  }

  /**
   * @brief Where the program can be after the instruction at pc; none if that cannot be told (a return from a trap, or
   * memory that cannot be read). @p read is `bool(std::uint64_t address, reloco::span<std::uint8_t> out)`. A sequence
   * from a load-reserved to its store-conditional counts as one instruction: a breakpoint inside would make the store
   * fail for ever.
   */
  template <typename Read> [[nodiscard]] static step_targets next(const frame_type &f, Read &&read) noexcept {
    step_targets out;
    const auto first = fetch(f.pc, read);
    if (!first)
      return out;
    if (is_amo(*first, 0b00010)) {
      std::uint64_t at = f.pc + 4;
      step_targets leaving;
      for (int i = 0; i < 16; ++i) {
        const auto code = fetch(at, read);
        if (!code)
          break;
        const std::uint64_t after = wrap(at + length(*code));
        if (is_amo(*code, 0b00011)) {
          for (std::size_t k = 0; k < leaving.count; ++k)
            if (leaving.at[k] < f.pc || leaving.at[k] >= after)
              out.add(leaving.at[k]);
          out.add(after);
          return out;
        }
        if (const auto to = branch_target(*code, at))
          leaving.add(*to);
        else if (jumps(*code))
          break;
        at = after;
      }
    }
    if (const auto to = successor(*first, f))
      out.add(*to);
    return out;
  }

  /** @brief What an exception with this cause and trap value is to a debugger; nothing if it is not for one. */
  [[nodiscard]] static constexpr reloco::optional<stop_reason> decode(Word cause, Word value) noexcept {
    switch (cause) {
    case 3:
      return stop_reason{stop_kind::breakpoint, gdb_signal::trap, 0};
    case 2:
      return stop_reason{stop_kind::fault, gdb_signal::illegal, 0};
    case 0:
    case 4:
    case 6:
      return stop_reason{stop_kind::fault, gdb_signal::bus, value};
    case 1:
    case 5:
    case 7:
    case 12:
    case 13:
    case 15:
      return stop_reason{stop_kind::fault, gdb_signal::segment, value};
    default:
      return reloco::nullopt;
    }
  }
  [[nodiscard]] static constexpr reloco::string_view target_xml() noexcept {
    if constexpr (sizeof(Word) == 8)
      return R"(<?xml version="1.0"?><!DOCTYPE target SYSTEM "gdb-target.dtd"><target><architecture>riscv:rv64</architecture>)"
             R"(<feature name="org.gnu.gdb.riscv.cpu">)"
             R"(<reg name="zero" bitsize="64"/><reg name="ra" bitsize="64" type="code_ptr"/>)"
             R"(<reg name="sp" bitsize="64" type="data_ptr"/><reg name="gp" bitsize="64" type="data_ptr"/>)"
             R"(<reg name="tp" bitsize="64" type="data_ptr"/><reg name="t0" bitsize="64"/><reg name="t1" bitsize="64"/>)"
             R"(<reg name="t2" bitsize="64"/><reg name="fp" bitsize="64" type="data_ptr"/><reg name="s1" bitsize="64"/>)"
             R"(<reg name="a0" bitsize="64"/><reg name="a1" bitsize="64"/><reg name="a2" bitsize="64"/>)"
             R"(<reg name="a3" bitsize="64"/><reg name="a4" bitsize="64"/><reg name="a5" bitsize="64"/>)"
             R"(<reg name="a6" bitsize="64"/><reg name="a7" bitsize="64"/><reg name="s2" bitsize="64"/>)"
             R"(<reg name="s3" bitsize="64"/><reg name="s4" bitsize="64"/><reg name="s5" bitsize="64"/>)"
             R"(<reg name="s6" bitsize="64"/><reg name="s7" bitsize="64"/><reg name="s8" bitsize="64"/>)"
             R"(<reg name="s9" bitsize="64"/><reg name="s10" bitsize="64"/><reg name="s11" bitsize="64"/>)"
             R"(<reg name="t3" bitsize="64"/><reg name="t4" bitsize="64"/><reg name="t5" bitsize="64"/>)"
             R"(<reg name="t6" bitsize="64"/><reg name="pc" bitsize="64" type="code_ptr"/></feature></target>)";
    else
      return R"(<?xml version="1.0"?><!DOCTYPE target SYSTEM "gdb-target.dtd"><target><architecture>riscv:rv32</architecture>)"
             R"(<feature name="org.gnu.gdb.riscv.cpu">)"
             R"(<reg name="zero" bitsize="32"/><reg name="ra" bitsize="32" type="code_ptr"/>)"
             R"(<reg name="sp" bitsize="32" type="data_ptr"/><reg name="gp" bitsize="32" type="data_ptr"/>)"
             R"(<reg name="tp" bitsize="32" type="data_ptr"/><reg name="t0" bitsize="32"/><reg name="t1" bitsize="32"/>)"
             R"(<reg name="t2" bitsize="32"/><reg name="fp" bitsize="32" type="data_ptr"/><reg name="s1" bitsize="32"/>)"
             R"(<reg name="a0" bitsize="32"/><reg name="a1" bitsize="32"/><reg name="a2" bitsize="32"/>)"
             R"(<reg name="a3" bitsize="32"/><reg name="a4" bitsize="32"/><reg name="a5" bitsize="32"/>)"
             R"(<reg name="a6" bitsize="32"/><reg name="a7" bitsize="32"/><reg name="s2" bitsize="32"/>)"
             R"(<reg name="s3" bitsize="32"/><reg name="s4" bitsize="32"/><reg name="s5" bitsize="32"/>)"
             R"(<reg name="s6" bitsize="32"/><reg name="s7" bitsize="32"/><reg name="s8" bitsize="32"/>)"
             R"(<reg name="s9" bitsize="32"/><reg name="s10" bitsize="32"/><reg name="s11" bitsize="32"/>)"
             R"(<reg name="t3" bitsize="32"/><reg name="t4" bitsize="32"/><reg name="t5" bitsize="32"/>)"
             R"(<reg name="t6" bitsize="32"/><reg name="pc" bitsize="32" type="code_ptr"/></feature></target>)";
  }

private:
  [[nodiscard]] static constexpr std::uint64_t wrap(std::uint64_t a) noexcept { return static_cast<Word>(a); }
  [[nodiscard]] static constexpr std::uint32_t bits(std::uint32_t v, unsigned low, unsigned n) noexcept {
    return (v >> low) & ((1u << n) - 1);
  }
  [[nodiscard]] static constexpr std::uint64_t extend(std::uint32_t v, unsigned sign) noexcept {
    const std::uint64_t top = std::uint64_t{1} << sign;
    return (v ^ top) - top;
  }
  [[nodiscard]] static constexpr std::uint64_t length(std::uint32_t code) noexcept { return (code & 3) == 3 ? 4 : 2; }

  template <typename Read>
  [[nodiscard]] static reloco::optional<std::uint32_t> fetch(std::uint64_t at, Read &&read) noexcept {
    reloco::array<std::uint8_t, 4> b{};
    if (!read(at, b.as_span().first(2)))
      return reloco::nullopt;
    if ((b[0] & 3) == 3 && !read(at + 2, b.as_span().subspan(2, 2)))
      return reloco::nullopt;
    return b[0] | (std::uint32_t{b[1]} << 8) | (std::uint32_t{b[2]} << 16) | (std::uint32_t{b[3]} << 24);
  }
  [[nodiscard]] static constexpr bool is_amo(std::uint32_t code, std::uint32_t kind) noexcept {
    return bits(code, 0, 7) == 0x2F && bits(code, 27, 5) == kind;
  }
  /** Where a conditional branch goes if it is taken. */
  [[nodiscard]] static constexpr reloco::optional<std::uint64_t> branch_target(std::uint32_t c,
                                                                               std::uint64_t at) noexcept {
    if (bits(c, 0, 7) == 0x63)
      return wrap(
          at +
          extend((bits(c, 31, 1) << 12) | (bits(c, 7, 1) << 11) | (bits(c, 25, 6) << 5) | (bits(c, 8, 4) << 1), 12));
    if (bits(c, 0, 2) == 1 && bits(c, 14, 2) == 3)
      return wrap(at + extend((bits(c, 12, 1) << 8) | (bits(c, 5, 2) << 6) | (bits(c, 2, 1) << 5) |
                                  (bits(c, 10, 2) << 3) | (bits(c, 3, 2) << 1),
                              8));
    return reloco::nullopt;
  }
  /** Goes elsewhere, always. */
  [[nodiscard]] static constexpr bool jumps(std::uint32_t c) noexcept {
    if (length(c) == 4)
      return bits(c, 0, 7) == 0x6F || bits(c, 0, 7) == 0x67 || returns(c);
    const std::uint32_t op = bits(c, 13, 3);
    return (bits(c, 0, 2) == 1 && (op == 5 || (op == 1 && sizeof(Word) == 4))) ||
           (bits(c, 0, 2) == 2 && op == 4 && bits(c, 2, 5) == 0 && bits(c, 7, 5) != 0);
  }
  /** sret, mret and the like. */
  [[nodiscard]] static constexpr bool returns(std::uint32_t c) noexcept {
    return c == 0x1020'0073 || c == 0x3020'0073 || c == 0x7020'0073 || c == 0x0020'0073;
  }

  [[nodiscard]] static constexpr reloco::optional<std::uint64_t> successor(std::uint32_t c,
                                                                           const frame_type &f) noexcept {
    const std::uint64_t pc = f.pc;
    if (const auto to = branch_target(c, pc))
      return taken(c, f) ? *to : wrap(pc + length(c));
    if (!jumps(c))
      return wrap(pc + length(c));
    if (length(c) == 4) {
      if (returns(c))
        return reloco::nullopt;
      if (bits(c, 0, 7) == 0x67)
        return wrap((get(f, bits(c, 15, 5)) + extend(bits(c, 20, 12), 11)) & ~std::uint64_t{1});
      return wrap(
          pc + extend((bits(c, 31, 1) << 20) | (bits(c, 12, 8) << 12) | (bits(c, 20, 1) << 11) | (bits(c, 21, 10) << 1),
                      20));
    }
    if (bits(c, 0, 2) == 2)
      return wrap(get(f, bits(c, 7, 5)) & ~std::uint64_t{1});
    return wrap(pc + extend((bits(c, 12, 1) << 11) | (bits(c, 11, 1) << 4) | (bits(c, 9, 2) << 8) |
                                (bits(c, 8, 1) << 10) | (bits(c, 7, 1) << 6) | (bits(c, 6, 1) << 7) |
                                (bits(c, 3, 3) << 1) | (bits(c, 2, 1) << 5),
                            11));
  }
  [[nodiscard]] static constexpr bool taken(std::uint32_t c, const frame_type &f) noexcept {
    if (length(c) == 2) {
      const bool zero = get(f, bits(c, 7, 3) + 8) == 0;
      return bits(c, 13, 1) == 0 ? zero : !zero;
    }
    using Signed = std::make_signed_t<Word>;
    const Word a = static_cast<Word>(get(f, bits(c, 15, 5)));
    const Word b = static_cast<Word>(get(f, bits(c, 20, 5)));
    const std::uint32_t how = bits(c, 12, 3);
    const bool holds = how < 2 ? a == b : how < 6 ? static_cast<Signed>(a) < static_cast<Signed>(b) : a < b;
    return holds != ((how & 1) != 0);
  }
};

namespace detail {
inline constexpr std::uint64_t x86_trap_flag = 1u << 8;

/** @brief What the two x86 have in common. */
struct gdb_x86 {
  static constexpr bool software_step = false;
  static constexpr unsigned trap_advance = 1; ///< `int3` has run when it is reported.
  static constexpr reloco::array<std::uint8_t, 1> trap{0xCC};
  [[nodiscard]] static constexpr std::size_t trap_size(std::size_t) noexcept { return 1; }
  [[nodiscard]] static constexpr std::size_t is_trap(reloco::span<const std::uint8_t> code) noexcept {
    return !code.empty() && code[0] == 0xCC ? 1 : 0;
  }
  /** @brief What exception @p vector is to a debugger; @p dr6 is for #DB, @p cr2 for #PF. The debug registers say which
   * address a watchpoint is for: `arch/x86/debug_regs.hpp`. */
  [[nodiscard]] static constexpr reloco::optional<stop_reason> decode(unsigned vector, std::uint64_t cr2 = 0,
                                                                      std::uint64_t dr6 = 0x4000) noexcept {
    switch (vector) {
    case 1:
      return stop_reason{(dr6 & 0x4000) != 0 ? stop_kind::step : stop_kind::hardware_breakpoint, gdb_signal::trap, 0};
    case 3:
      return stop_reason{stop_kind::breakpoint, gdb_signal::trap, 0};
    case 0:
    case 16:
    case 19:
      return stop_reason{stop_kind::fault, gdb_signal::arithmetic, 0};
    case 6:
      return stop_reason{stop_kind::fault, gdb_signal::illegal, 0};
    case 11:
    case 12:
    case 13:
    case 14:
      return stop_reason{stop_kind::fault, gdb_signal::segment, cr2};
    case 17:
      return stop_reason{stop_kind::fault, gdb_signal::bus, 0};
    case 8:
    case 18:
      return stop_reason{stop_kind::fault, gdb_signal::abort, 0};
    default:
      return reloco::nullopt;
    }
  }
};
} // namespace detail

/** @brief x86-64. Steps with the trap flag. */
struct gdb_x86_64 : detail::gdb_x86 {
  using frame_type = x86_64_frame;
  static constexpr unsigned registers = 24;
  static constexpr unsigned sp_register = 7;
  static constexpr unsigned pc_register = 16;

  [[nodiscard]] static constexpr std::size_t register_size(unsigned n) noexcept { return n <= 16 ? 8 : 4; }
  [[nodiscard]] static constexpr std::uint64_t get(const frame_type &f, unsigned n) noexcept {
    return n < 16 ? f.r[n] : n == 16 ? f.rip : n == 17 ? f.rflags : f.segments[n - 18];
  }
  static constexpr void set(frame_type &f, unsigned n, std::uint64_t v) noexcept {
    (n < 16 ? f.r[n] : n == 16 ? f.rip : n == 17 ? f.rflags : f.segments[n - 18]) = v;
  }
  [[nodiscard]] static constexpr std::uint64_t begin_step(frame_type &f) noexcept {
    const std::uint64_t was = f.rflags & detail::x86_trap_flag;
    f.rflags |= detail::x86_trap_flag;
    return was;
  }
  static constexpr void end_step(frame_type &f, std::uint64_t was) noexcept {
    f.rflags = (f.rflags & ~detail::x86_trap_flag) | was;
  }
  /** @brief Only the name: GDB's own list of registers is the one used here. */
  [[nodiscard]] static constexpr reloco::string_view target_xml() noexcept {
    return R"(<?xml version="1.0"?><!DOCTYPE target SYSTEM "gdb-target.dtd"><target><architecture>i386:x86-64</architecture></target>)";
  }
};

/** @brief 32-bit x86. */
struct gdb_i386 : detail::gdb_x86 {
  using frame_type = i386_frame;
  static constexpr unsigned registers = 16;
  static constexpr unsigned sp_register = 4;
  static constexpr unsigned pc_register = 8;

  [[nodiscard]] static constexpr std::size_t register_size(unsigned) noexcept { return 4; }
  [[nodiscard]] static constexpr std::uint64_t get(const frame_type &f, unsigned n) noexcept {
    return n < 8 ? f.r[n] : n == 8 ? f.eip : n == 9 ? f.eflags : f.segments[n - 10];
  }
  static constexpr void set(frame_type &f, unsigned n, std::uint64_t v) noexcept {
    (n < 8 ? f.r[n] : n == 8 ? f.eip : n == 9 ? f.eflags : f.segments[n - 10]) = static_cast<std::uint32_t>(v);
  }
  [[nodiscard]] static constexpr std::uint64_t begin_step(frame_type &f) noexcept {
    const std::uint64_t was = f.eflags & detail::x86_trap_flag;
    f.eflags |= static_cast<std::uint32_t>(detail::x86_trap_flag);
    return was;
  }
  static constexpr void end_step(frame_type &f, std::uint64_t was) noexcept {
    f.eflags = static_cast<std::uint32_t>((f.eflags & ~detail::x86_trap_flag) | was);
  }
  [[nodiscard]] static constexpr reloco::string_view target_xml() noexcept {
    return R"(<?xml version="1.0"?><!DOCTYPE target SYSTEM "gdb-target.dtd"><target><architecture>i386</architecture></target>)";
  }
};

} // namespace structo::debug
