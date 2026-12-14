// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3_hyp_interface.hpp
 * @brief `structo::arch::arm64::gicv3_hyp_interface`: the GICv3 hypervisor system registers (`ICH_*_EL2`) of an
 * AArch64 CPU at EL2, as the `HypInterface` policy of `structo::arch::arm::gicv3_hyp`. List registers 0..15 and
 * active-priority registers 0..3 are reached by number; one past what `ICH_VTR_EL2` reports is UNDEFINED.
 *
 * Defined only when compiling for AArch64; AArch32 has `arch/arm/gicv3_hyp_interface.hpp`.
 */

#include <cstdint>

#if defined(__aarch64__)

namespace structo::arch::arm64 {

class gicv3_hyp_interface {
public:
  [[nodiscard]] std::uint64_t read_hcr() const noexcept { return read<0>(); }
  void write_hcr(std::uint64_t v) noexcept { asm volatile("msr S3_4_C12_C11_0, %0" ::"r"(v) : "memory"); }
  [[nodiscard]] std::uint64_t read_vtr() const noexcept { return read<1>(); }
  [[nodiscard]] std::uint64_t read_misr() const noexcept { return read<2>(); }
  [[nodiscard]] std::uint64_t read_eisr() const noexcept { return read<3>(); }
  [[nodiscard]] std::uint64_t read_elrsr() const noexcept { return read<5>(); }
  [[nodiscard]] std::uint64_t read_vmcr() const noexcept { return read<7>(); }
  void write_vmcr(std::uint64_t v) noexcept { asm volatile("msr S3_4_C12_C11_7, %0" ::"r"(v) : "memory"); }

  [[nodiscard]] std::uint32_t read_ap0r(std::uint32_t n) const noexcept {
    std::uint64_t v = 0;
    switch (n) {
    case 0:
      asm volatile("mrs %0, S3_4_C12_C8_0" : "=r"(v));
      break;
    case 1:
      asm volatile("mrs %0, S3_4_C12_C8_1" : "=r"(v));
      break;
    case 2:
      asm volatile("mrs %0, S3_4_C12_C8_2" : "=r"(v));
      break;
    case 3:
      asm volatile("mrs %0, S3_4_C12_C8_3" : "=r"(v));
      break;
    default:
      break;
    }
    return static_cast<std::uint32_t>(v);
  }
  void write_ap0r(std::uint32_t n, std::uint32_t value) noexcept {
    const std::uint64_t v = value;
    switch (n) {
    case 0:
      asm volatile("msr S3_4_C12_C8_0, %0" ::"r"(v) : "memory");
      break;
    case 1:
      asm volatile("msr S3_4_C12_C8_1, %0" ::"r"(v) : "memory");
      break;
    case 2:
      asm volatile("msr S3_4_C12_C8_2, %0" ::"r"(v) : "memory");
      break;
    case 3:
      asm volatile("msr S3_4_C12_C8_3, %0" ::"r"(v) : "memory");
      break;
    default:
      break;
    }
  }
  [[nodiscard]] std::uint32_t read_ap1r(std::uint32_t n) const noexcept {
    std::uint64_t v = 0;
    switch (n) {
    case 0:
      asm volatile("mrs %0, S3_4_C12_C9_0" : "=r"(v));
      break;
    case 1:
      asm volatile("mrs %0, S3_4_C12_C9_1" : "=r"(v));
      break;
    case 2:
      asm volatile("mrs %0, S3_4_C12_C9_2" : "=r"(v));
      break;
    case 3:
      asm volatile("mrs %0, S3_4_C12_C9_3" : "=r"(v));
      break;
    default:
      break;
    }
    return static_cast<std::uint32_t>(v);
  }
  void write_ap1r(std::uint32_t n, std::uint32_t value) noexcept {
    const std::uint64_t v = value;
    switch (n) {
    case 0:
      asm volatile("msr S3_4_C12_C9_0, %0" ::"r"(v) : "memory");
      break;
    case 1:
      asm volatile("msr S3_4_C12_C9_1, %0" ::"r"(v) : "memory");
      break;
    case 2:
      asm volatile("msr S3_4_C12_C9_2, %0" ::"r"(v) : "memory");
      break;
    case 3:
      asm volatile("msr S3_4_C12_C9_3, %0" ::"r"(v) : "memory");
      break;
    default:
      break;
    }
  }

  [[nodiscard]] std::uint64_t read_lr(std::uint32_t n) const noexcept {
    std::uint64_t v = 0;
    switch (n) {
    case 0:
      asm volatile("mrs %0, S3_4_C12_C12_0" : "=r"(v));
      break;
    case 1:
      asm volatile("mrs %0, S3_4_C12_C12_1" : "=r"(v));
      break;
    case 2:
      asm volatile("mrs %0, S3_4_C12_C12_2" : "=r"(v));
      break;
    case 3:
      asm volatile("mrs %0, S3_4_C12_C12_3" : "=r"(v));
      break;
    case 4:
      asm volatile("mrs %0, S3_4_C12_C12_4" : "=r"(v));
      break;
    case 5:
      asm volatile("mrs %0, S3_4_C12_C12_5" : "=r"(v));
      break;
    case 6:
      asm volatile("mrs %0, S3_4_C12_C12_6" : "=r"(v));
      break;
    case 7:
      asm volatile("mrs %0, S3_4_C12_C12_7" : "=r"(v));
      break;
    case 8:
      asm volatile("mrs %0, S3_4_C12_C13_0" : "=r"(v));
      break;
    case 9:
      asm volatile("mrs %0, S3_4_C12_C13_1" : "=r"(v));
      break;
    case 10:
      asm volatile("mrs %0, S3_4_C12_C13_2" : "=r"(v));
      break;
    case 11:
      asm volatile("mrs %0, S3_4_C12_C13_3" : "=r"(v));
      break;
    case 12:
      asm volatile("mrs %0, S3_4_C12_C13_4" : "=r"(v));
      break;
    case 13:
      asm volatile("mrs %0, S3_4_C12_C13_5" : "=r"(v));
      break;
    case 14:
      asm volatile("mrs %0, S3_4_C12_C13_6" : "=r"(v));
      break;
    case 15:
      asm volatile("mrs %0, S3_4_C12_C13_7" : "=r"(v));
      break;
    default:
      break;
    }
    return v;
  }
  void write_lr(std::uint32_t n, std::uint64_t v) noexcept {
    switch (n) {
    case 0:
      asm volatile("msr S3_4_C12_C12_0, %0" ::"r"(v) : "memory");
      break;
    case 1:
      asm volatile("msr S3_4_C12_C12_1, %0" ::"r"(v) : "memory");
      break;
    case 2:
      asm volatile("msr S3_4_C12_C12_2, %0" ::"r"(v) : "memory");
      break;
    case 3:
      asm volatile("msr S3_4_C12_C12_3, %0" ::"r"(v) : "memory");
      break;
    case 4:
      asm volatile("msr S3_4_C12_C12_4, %0" ::"r"(v) : "memory");
      break;
    case 5:
      asm volatile("msr S3_4_C12_C12_5, %0" ::"r"(v) : "memory");
      break;
    case 6:
      asm volatile("msr S3_4_C12_C12_6, %0" ::"r"(v) : "memory");
      break;
    case 7:
      asm volatile("msr S3_4_C12_C12_7, %0" ::"r"(v) : "memory");
      break;
    case 8:
      asm volatile("msr S3_4_C12_C13_0, %0" ::"r"(v) : "memory");
      break;
    case 9:
      asm volatile("msr S3_4_C12_C13_1, %0" ::"r"(v) : "memory");
      break;
    case 10:
      asm volatile("msr S3_4_C12_C13_2, %0" ::"r"(v) : "memory");
      break;
    case 11:
      asm volatile("msr S3_4_C12_C13_3, %0" ::"r"(v) : "memory");
      break;
    case 12:
      asm volatile("msr S3_4_C12_C13_4, %0" ::"r"(v) : "memory");
      break;
    case 13:
      asm volatile("msr S3_4_C12_C13_5, %0" ::"r"(v) : "memory");
      break;
    case 14:
      asm volatile("msr S3_4_C12_C13_6, %0" ::"r"(v) : "memory");
      break;
    case 15:
      asm volatile("msr S3_4_C12_C13_7, %0" ::"r"(v) : "memory");
      break;
    default:
      break;
    }
  }

private:
  /** `ICH_*_EL2` in the `S3_4_C12_C11_<op2>` group. */
  template <int Op2> [[nodiscard]] static std::uint64_t read() noexcept {
    std::uint64_t v;
    if constexpr (Op2 == 0)
      asm volatile("mrs %0, S3_4_C12_C11_0" : "=r"(v));
    else if constexpr (Op2 == 1)
      asm volatile("mrs %0, S3_4_C12_C11_1" : "=r"(v));
    else if constexpr (Op2 == 2)
      asm volatile("mrs %0, S3_4_C12_C11_2" : "=r"(v));
    else if constexpr (Op2 == 3)
      asm volatile("mrs %0, S3_4_C12_C11_3" : "=r"(v));
    else if constexpr (Op2 == 5)
      asm volatile("mrs %0, S3_4_C12_C11_5" : "=r"(v));
    else
      asm volatile("mrs %0, S3_4_C12_C11_7" : "=r"(v));
    return v;
  }
};

} // namespace structo::arch::arm64

#endif // defined(__aarch64__)
