// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file cpu_frame.hpp
 * @brief The registers of an interrupted program, as an exception entry saves them and restores them again: what the
 * GDB stub (`gdb_stub.hpp`) and crash dumps (`crash_dump.hpp`) look at. The layouts are fixed, for assembly code: every
 * field is one register wide, in the order given here.
 */

#include <reloco/array.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace structo::debug {

/** @brief AArch64: 34 values of 8 bytes. */
struct arm64_frame {
  reloco::array<std::uint64_t, 31> x{};
  std::uint64_t sp = 0;     ///< Of the interrupted program.
  std::uint64_t pc = 0;     ///< ELR.
  std::uint64_t pstate = 0; ///< SPSR.
};

/** @brief 32-bit Arm: 17 values of 4 bytes. */
struct arm_frame {
  reloco::array<std::uint32_t, 13> r{}; ///< r0 to r12.
  std::uint32_t sp = 0;                 ///< Of the interrupted program, like lr.
  std::uint32_t lr = 0;
  std::uint32_t pc = 0;   ///< The interrupted instruction: LR of the exception's mode less 2, 4 or 8.
  std::uint32_t cpsr = 0; ///< SPSR.
};

/** @brief RISC-V, for `std::uint32_t` or `std::uint64_t`: 34 values. */
template <typename Word> struct riscv_frame {
  static_assert(std::is_same_v<Word, std::uint32_t> || std::is_same_v<Word, std::uint64_t>);
  reloco::array<Word, 32> x{}; ///< x0 is not used.
  Word pc = 0;                 ///< sepc or mepc.
  Word status = 0;             ///< sstatus or mstatus.
};

/** @brief x86-64: 24 values of 8 bytes. */
struct x86_64_frame {
  /** rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp, r8 to r15. */
  reloco::array<std::uint64_t, 16> r{};
  std::uint64_t rip = 0;
  std::uint64_t rflags = 0;
  reloco::array<std::uint64_t, 6> segments{}; ///< cs, ss, ds, es, fs, gs.
};

/** @brief 32-bit x86: 16 values of 4 bytes. */
struct i386_frame {
  /** eax, ecx, edx, ebx, esp, ebp, esi, edi. */
  reloco::array<std::uint32_t, 8> r{};
  std::uint32_t eip = 0;
  std::uint32_t eflags = 0;
  reloco::array<std::uint32_t, 6> segments{}; ///< cs, ss, ds, es, fs, gs.
};

static_assert(sizeof(arm64_frame) == 34 * 8 && sizeof(riscv_frame<std::uint64_t>) == 34 * 8 &&
              sizeof(riscv_frame<std::uint32_t>) == 34 * 4 && sizeof(x86_64_frame) == 24 * 8 &&
              sizeof(i386_frame) == 16 * 4 && sizeof(arm_frame) == 17 * 4);

} // namespace structo::debug
