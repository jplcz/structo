// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file start_image.hpp
 * @brief `structo::boot::start_image()`: runs a program that was just copied to memory, on 32- and 64-bit Arm, RISC-V
 * and x86; `structo::boot::sync_instructions()`: makes the CPU see new code.
 */

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::boot {

/**
 * @brief After writing code to @p code: writes the data caches back and drops old instructions, on all CPUs of the
 * inner shareable domain on Arm, on this hart on RISC-V. x86 does this by itself.
 */
inline void sync_instructions(reloco::span<const std::byte> code) noexcept {
  RELOCO_UNSAFE("cache maintenance of memory the caller has; it changes no data") {
    [[maybe_unused]] const auto begin = reinterpret_cast<std::uintptr_t>(code.data());
    [[maybe_unused]] const std::uintptr_t end = begin + code.size();
#if defined(__aarch64__)
    std::uint64_t ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const std::uintptr_t data_line = std::uintptr_t{4} << ((ctr >> 16) & 15);
    const std::uintptr_t instruction_line = std::uintptr_t{4} << (ctr & 15);
    for (std::uintptr_t a = begin & ~(data_line - 1); a < end; a += data_line)
      asm volatile("dc cvau, %0" ::"r"(a) : "memory");
    asm volatile("dsb ish" ::: "memory");
    for (std::uintptr_t a = begin & ~(instruction_line - 1); a < end; a += instruction_line)
      asm volatile("ic ivau, %0" ::"r"(a) : "memory");
    asm volatile("dsb ish; isb" ::: "memory");
#elif defined(__arm__)
    std::uint32_t ctr;
    asm volatile("mrc p15, 0, %0, c0, c0, 1" : "=r"(ctr));
    const std::uintptr_t data_line = std::uintptr_t{4} << ((ctr >> 16) & 15);
    const std::uintptr_t instruction_line = std::uintptr_t{4} << (ctr & 15);
    for (std::uintptr_t a = begin & ~(data_line - 1); a < end; a += data_line)
      asm volatile("mcr p15, 0, %0, c7, c11, 1" ::"r"(a) : "memory"); // DCCMVAU
    asm volatile("dsb" ::: "memory");
    for (std::uintptr_t a = begin & ~(instruction_line - 1); a < end; a += instruction_line)
      asm volatile("mcr p15, 0, %0, c7, c5, 1" ::"r"(a) : "memory");         // ICIMVAU
    asm volatile("mcr p15, 0, %0, c7, c1, 6; dsb; isb" ::"r"(0) : "memory"); // BPIALLIS
#elif defined(__riscv)
    asm volatile("fence rw, rw; fence.i" ::: "memory");
#endif
  }
}

/**
 * @brief Jumps to the first instruction of @p program, with two arguments as for a C function. Does not return.
 *
 * The program gets the CPU as it is: privilege, stack, page tables. Mask interrupts and stop every device that writes
 * to memory before. On 32-bit Arm it starts in A32 state.
 *
 * Unsafe: whatever is in @p program runs. Check it first, as `ab_loader::load()` does.
 */
RELOCO_UNSAFE("callers pass a program they trust, linked for where it is")
[[noreturn]] inline void start_image(reloco::span<const std::byte> program, std::uintptr_t first,
                                     std::uintptr_t second) noexcept {
  sync_instructions(program);
  RELOCO_UNSAFE("the caller vouches for the program") {
    using entry = void (*)(std::uintptr_t, std::uintptr_t);
    reinterpret_cast<entry>(reinterpret_cast<std::uintptr_t>(program.data()))(first, second);
  }
  for (;;) {
  }
}

} // namespace structo::boot
