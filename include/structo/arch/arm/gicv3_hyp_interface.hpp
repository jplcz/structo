// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3_hyp_interface.hpp
 * @brief `structo::arch::arm::gicv3_hyp_interface`: the GICv3 hypervisor system registers (`ICH_*`, CP15 with
 * opc1 4) of an AArch32 CPU in Hyp mode, as the `HypInterface` policy of `structo::arch::arm::gicv3_hyp`. A list
 * register is two 32-bit registers, `ICH_LR<n>` (bits [31:0]) and `ICH_LRC<n>` (bits [63:32]).
 *
 * Defined only when compiling for AArch32; AArch64 has `arch/arm64/gicv3_hyp_interface.hpp`.
 */

#include <cstdint>

#if defined(__arm__) && !defined(__aarch64__)

namespace structo::arch::arm {

class gicv3_hyp_interface {
public:
  [[nodiscard]] std::uint64_t read_hcr() const noexcept {
    std::uint32_t v;
    asm volatile("mrc p15, 4, %0, c12, c11, 0" : "=r"(v));
    return v;
  }
  void write_hcr(std::uint64_t v) noexcept {
    asm volatile("mcr p15, 4, %0, c12, c11, 0" ::"r"(static_cast<std::uint32_t>(v)) : "memory");
  }
  [[nodiscard]] std::uint64_t read_vtr() const noexcept {
    std::uint32_t v;
    asm volatile("mrc p15, 4, %0, c12, c11, 1" : "=r"(v));
    return v;
  }
  [[nodiscard]] std::uint64_t read_misr() const noexcept {
    std::uint32_t v;
    asm volatile("mrc p15, 4, %0, c12, c11, 2" : "=r"(v));
    return v;
  }
  [[nodiscard]] std::uint64_t read_eisr() const noexcept {
    std::uint32_t v;
    asm volatile("mrc p15, 4, %0, c12, c11, 3" : "=r"(v));
    return v;
  }
  [[nodiscard]] std::uint64_t read_elrsr() const noexcept {
    std::uint32_t v;
    asm volatile("mrc p15, 4, %0, c12, c11, 5" : "=r"(v));
    return v;
  }
  [[nodiscard]] std::uint64_t read_vmcr() const noexcept {
    std::uint32_t v;
    asm volatile("mrc p15, 4, %0, c12, c11, 7" : "=r"(v));
    return v;
  }
  void write_vmcr(std::uint64_t v) noexcept {
    asm volatile("mcr p15, 4, %0, c12, c11, 7" ::"r"(static_cast<std::uint32_t>(v)) : "memory");
  }

  [[nodiscard]] std::uint32_t read_ap0r(std::uint32_t n) const noexcept {
    std::uint32_t v = 0;
    switch (n) {
    case 0:
      asm volatile("mrc p15, 4, %0, c12, c8, 0" : "=r"(v));
      break;
    case 1:
      asm volatile("mrc p15, 4, %0, c12, c8, 1" : "=r"(v));
      break;
    case 2:
      asm volatile("mrc p15, 4, %0, c12, c8, 2" : "=r"(v));
      break;
    case 3:
      asm volatile("mrc p15, 4, %0, c12, c8, 3" : "=r"(v));
      break;
    default:
      break;
    }
    return v;
  }
  void write_ap0r(std::uint32_t n, std::uint32_t v) noexcept {
    switch (n) {
    case 0:
      asm volatile("mcr p15, 4, %0, c12, c8, 0" ::"r"(v) : "memory");
      break;
    case 1:
      asm volatile("mcr p15, 4, %0, c12, c8, 1" ::"r"(v) : "memory");
      break;
    case 2:
      asm volatile("mcr p15, 4, %0, c12, c8, 2" ::"r"(v) : "memory");
      break;
    case 3:
      asm volatile("mcr p15, 4, %0, c12, c8, 3" ::"r"(v) : "memory");
      break;
    default:
      break;
    }
  }
  [[nodiscard]] std::uint32_t read_ap1r(std::uint32_t n) const noexcept {
    std::uint32_t v = 0;
    switch (n) {
    case 0:
      asm volatile("mrc p15, 4, %0, c12, c9, 0" : "=r"(v));
      break;
    case 1:
      asm volatile("mrc p15, 4, %0, c12, c9, 1" : "=r"(v));
      break;
    case 2:
      asm volatile("mrc p15, 4, %0, c12, c9, 2" : "=r"(v));
      break;
    case 3:
      asm volatile("mrc p15, 4, %0, c12, c9, 3" : "=r"(v));
      break;
    default:
      break;
    }
    return v;
  }
  void write_ap1r(std::uint32_t n, std::uint32_t v) noexcept {
    switch (n) {
    case 0:
      asm volatile("mcr p15, 4, %0, c12, c9, 0" ::"r"(v) : "memory");
      break;
    case 1:
      asm volatile("mcr p15, 4, %0, c12, c9, 1" ::"r"(v) : "memory");
      break;
    case 2:
      asm volatile("mcr p15, 4, %0, c12, c9, 2" ::"r"(v) : "memory");
      break;
    case 3:
      asm volatile("mcr p15, 4, %0, c12, c9, 3" ::"r"(v) : "memory");
      break;
    default:
      break;
    }
  }

  [[nodiscard]] std::uint64_t read_lr(std::uint32_t n) const noexcept {
    std::uint32_t lo = 0;
    std::uint32_t hi = 0;
    switch (n) {
    case 0:
      asm volatile("mrc p15, 4, %0, c12, c12, 0\n\tmrc p15, 4, %1, c12, c14, 0" : "=r"(lo), "=r"(hi));
      break;
    case 1:
      asm volatile("mrc p15, 4, %0, c12, c12, 1\n\tmrc p15, 4, %1, c12, c14, 1" : "=r"(lo), "=r"(hi));
      break;
    case 2:
      asm volatile("mrc p15, 4, %0, c12, c12, 2\n\tmrc p15, 4, %1, c12, c14, 2" : "=r"(lo), "=r"(hi));
      break;
    case 3:
      asm volatile("mrc p15, 4, %0, c12, c12, 3\n\tmrc p15, 4, %1, c12, c14, 3" : "=r"(lo), "=r"(hi));
      break;
    case 4:
      asm volatile("mrc p15, 4, %0, c12, c12, 4\n\tmrc p15, 4, %1, c12, c14, 4" : "=r"(lo), "=r"(hi));
      break;
    case 5:
      asm volatile("mrc p15, 4, %0, c12, c12, 5\n\tmrc p15, 4, %1, c12, c14, 5" : "=r"(lo), "=r"(hi));
      break;
    case 6:
      asm volatile("mrc p15, 4, %0, c12, c12, 6\n\tmrc p15, 4, %1, c12, c14, 6" : "=r"(lo), "=r"(hi));
      break;
    case 7:
      asm volatile("mrc p15, 4, %0, c12, c12, 7\n\tmrc p15, 4, %1, c12, c14, 7" : "=r"(lo), "=r"(hi));
      break;
    case 8:
      asm volatile("mrc p15, 4, %0, c12, c13, 0\n\tmrc p15, 4, %1, c12, c15, 0" : "=r"(lo), "=r"(hi));
      break;
    case 9:
      asm volatile("mrc p15, 4, %0, c12, c13, 1\n\tmrc p15, 4, %1, c12, c15, 1" : "=r"(lo), "=r"(hi));
      break;
    case 10:
      asm volatile("mrc p15, 4, %0, c12, c13, 2\n\tmrc p15, 4, %1, c12, c15, 2" : "=r"(lo), "=r"(hi));
      break;
    case 11:
      asm volatile("mrc p15, 4, %0, c12, c13, 3\n\tmrc p15, 4, %1, c12, c15, 3" : "=r"(lo), "=r"(hi));
      break;
    case 12:
      asm volatile("mrc p15, 4, %0, c12, c13, 4\n\tmrc p15, 4, %1, c12, c15, 4" : "=r"(lo), "=r"(hi));
      break;
    case 13:
      asm volatile("mrc p15, 4, %0, c12, c13, 5\n\tmrc p15, 4, %1, c12, c15, 5" : "=r"(lo), "=r"(hi));
      break;
    case 14:
      asm volatile("mrc p15, 4, %0, c12, c13, 6\n\tmrc p15, 4, %1, c12, c15, 6" : "=r"(lo), "=r"(hi));
      break;
    case 15:
      asm volatile("mrc p15, 4, %0, c12, c13, 7\n\tmrc p15, 4, %1, c12, c15, 7" : "=r"(lo), "=r"(hi));
      break;
    default:
      break;
    }
    return (std::uint64_t{hi} << 32) | lo;
  }
  void write_lr(std::uint32_t n, std::uint64_t v) noexcept {
    const std::uint32_t lo = static_cast<std::uint32_t>(v);
    const std::uint32_t hi = static_cast<std::uint32_t>(v >> 32);
    switch (n) {
    case 0:
      asm volatile("mcr p15, 4, %0, c12, c12, 0\n\tmcr p15, 4, %1, c12, c14, 0" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 1:
      asm volatile("mcr p15, 4, %0, c12, c12, 1\n\tmcr p15, 4, %1, c12, c14, 1" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 2:
      asm volatile("mcr p15, 4, %0, c12, c12, 2\n\tmcr p15, 4, %1, c12, c14, 2" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 3:
      asm volatile("mcr p15, 4, %0, c12, c12, 3\n\tmcr p15, 4, %1, c12, c14, 3" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 4:
      asm volatile("mcr p15, 4, %0, c12, c12, 4\n\tmcr p15, 4, %1, c12, c14, 4" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 5:
      asm volatile("mcr p15, 4, %0, c12, c12, 5\n\tmcr p15, 4, %1, c12, c14, 5" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 6:
      asm volatile("mcr p15, 4, %0, c12, c12, 6\n\tmcr p15, 4, %1, c12, c14, 6" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 7:
      asm volatile("mcr p15, 4, %0, c12, c12, 7\n\tmcr p15, 4, %1, c12, c14, 7" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 8:
      asm volatile("mcr p15, 4, %0, c12, c13, 0\n\tmcr p15, 4, %1, c12, c15, 0" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 9:
      asm volatile("mcr p15, 4, %0, c12, c13, 1\n\tmcr p15, 4, %1, c12, c15, 1" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 10:
      asm volatile("mcr p15, 4, %0, c12, c13, 2\n\tmcr p15, 4, %1, c12, c15, 2" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 11:
      asm volatile("mcr p15, 4, %0, c12, c13, 3\n\tmcr p15, 4, %1, c12, c15, 3" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 12:
      asm volatile("mcr p15, 4, %0, c12, c13, 4\n\tmcr p15, 4, %1, c12, c15, 4" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 13:
      asm volatile("mcr p15, 4, %0, c12, c13, 5\n\tmcr p15, 4, %1, c12, c15, 5" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 14:
      asm volatile("mcr p15, 4, %0, c12, c13, 6\n\tmcr p15, 4, %1, c12, c15, 6" ::"r"(lo), "r"(hi) : "memory");
      break;
    case 15:
      asm volatile("mcr p15, 4, %0, c12, c13, 7\n\tmcr p15, 4, %1, c12, c15, 7" ::"r"(lo), "r"(hi) : "memory");
      break;
    default:
      break;
    }
  }
};

} // namespace structo::arch::arm

#endif // defined(__arm__) && !defined(__aarch64__)
