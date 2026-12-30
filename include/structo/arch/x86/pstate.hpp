// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file pstate.hpp
 * @brief The speeds of x86 CPUs, for `power::cpu_frequency`: `intel_hwp` (Speed Shift, from 2015 on), `intel_pstate`
 * (Enhanced SpeedStep) and `amd_pstate` (family 17h and newer).
 *
 * @code
 * structo::arch::x86::intel_hwp<> driver; // on each CPU: these registers belong to it
 * RELOCO_RETURN_IF_ERROR(driver.enable());
 * reloco::array<structo::power::operating_point, 64> storage;
 * structo::power::cpu_frequency domain(driver.points(storage), driver);
 * @endcode
 *
 * Which one the CPU has is in CPUID: HWP in leaf 6, EAX bit 7; SpeedStep in leaf 1, ECX bit 7; AMD's in leaf
 * 0x8000'0007, EDX bit 7. Reading a register that is not there raises #GP. Privileged (CPL0).
 */

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/power/cpu_frequency.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::x86 {

#if defined(__i386__) || defined(__x86_64__)
/** @brief The model-specific registers of this CPU. */
struct cpu_msrs {
  [[nodiscard]] static std::uint64_t read(std::uint32_t msr) noexcept {
    RELOCO_UNSAFE("rdmsr writes only the local registers named as outputs") {
      std::uint32_t low = 0, high = 0;
      asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
      return low | (std::uint64_t{high} << 32);
    }
  }
  static void write(std::uint32_t msr, std::uint64_t value) noexcept {
    RELOCO_UNSAFE("only for registers that set the CPU's speed, below") {
      asm volatile("wrmsr" ::"c"(msr), "a"(static_cast<std::uint32_t>(value & 0xFFFF'FFFF)),
                   "d"(static_cast<std::uint32_t>(value >> 32)));
    }
  }
};
#else
struct cpu_msrs; ///< Elsewhere give the drivers a stand-in.
#endif

namespace detail {
/** One point for each multiple of the bus clock from @p low to @p high. */
template <typename Fn>
[[nodiscard]] constexpr reloco::span<const power::operating_point>
pstate_points(reloco::span<power::operating_point> out RELOCO_LIFETIMEBOUND, std::uint32_t low, std::uint32_t high,
              Fn khz) noexcept {
  low = low == 0 ? 1 : low;
  if (high < low || out.empty())
    return out.first(0);
  // Too many: at equal distances, the highest always among them.
  const std::uint64_t all = std::uint64_t{high - low} + 1;
  const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(all, out.size()));
  for (std::uint32_t i = 0; i < n; ++i)
    out[i] = power::operating_point{khz(n == 1 ? high : low + (high - low) * i / (n - 1))};
  return out.first(n);
}
} // namespace detail

/** @brief Hardware-controlled performance states. The CPU chooses by itself up to the speed that is set. */
template <typename Msrs = cpu_msrs> class intel_hwp {
public:
  /** @param bus_khz What a step of the ratio stands for. @param preference 0: speed, 255: saving energy. */
  explicit constexpr intel_hwp(std::uint32_t bus_khz = 100'000, std::uint8_t preference = 128) noexcept
      : bus_khz_(bus_khz), preference_(preference) {}

  /** @brief Turns it on, which only a reset undoes. */
  [[nodiscard]] reloco::result<void> enable() const noexcept {
    Msrs::write(0x770, Msrs::read(0x770) | 1);
    if ((Msrs::read(0x770) & 1) == 0 || (Msrs::read(0x771) & 0xFF) == 0 || bus_khz_ == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return {};
  }
  [[nodiscard]] reloco::span<const power::operating_point>
  points(reloco::span<power::operating_point> out RELOCO_LIFETIMEBOUND) const noexcept {
    const std::uint64_t caps = Msrs::read(0x771); // highest in bits 0 to 7, lowest in 24 to 31
    return detail::pstate_points(out, static_cast<std::uint32_t>((caps >> 24) & 0xFF),
                                 static_cast<std::uint32_t>(caps & 0xFF),
                                 [this](std::uint32_t r) { return r * bus_khz_; });
  }
  [[nodiscard]] reloco::result<void> set(const power::operating_point &p) const noexcept {
    const std::uint32_t highest = p.khz / bus_khz_;
    const auto lowest = static_cast<std::uint32_t>((Msrs::read(0x771) >> 24) & 0xFF);
    if (highest == 0 || highest > 0xFF)
      return reloco::unexpected(reloco::error::out_of_range);
    Msrs::write(0x774, (lowest < highest ? lowest : highest) | (highest << 8) | (std::uint32_t{preference_} << 24));
    return {};
  }

private:
  std::uint32_t bus_khz_;
  std::uint8_t preference_;
};

/** @brief Software sets the ratio. */
template <typename Msrs = cpu_msrs> class intel_pstate {
public:
  explicit constexpr intel_pstate(std::uint32_t bus_khz = 100'000) noexcept : bus_khz_(bus_khz) {}

  /** @brief From the ratio of the lowest power to the highest one without turbo. */
  [[nodiscard]] reloco::span<const power::operating_point>
  points(reloco::span<power::operating_point> out RELOCO_LIFETIMEBOUND) const noexcept {
    const std::uint64_t info = Msrs::read(0xCE);
    return detail::pstate_points(out, static_cast<std::uint32_t>((info >> 40) & 0xFF),
                                 static_cast<std::uint32_t>((info >> 8) & 0xFF),
                                 [this](std::uint32_t r) { return r * bus_khz_; });
  }
  [[nodiscard]] reloco::result<void> set(const power::operating_point &p) const noexcept {
    const std::uint32_t ratio = bus_khz_ == 0 ? 0 : p.khz / bus_khz_;
    if (ratio == 0 || ratio > 0xFF)
      return reloco::unexpected(reloco::error::out_of_range);
    Msrs::write(0x199, (Msrs::read(0x199) & ~std::uint64_t{0xFFFF}) | (ratio << 8));
    return {};
  }

private:
  std::uint32_t bus_khz_;
};

/** @brief Up to eight states that the firmware defined. */
template <typename Msrs = cpu_msrs> class amd_pstate {
public:
  [[nodiscard]] reloco::span<const power::operating_point>
  points(reloco::span<power::operating_point> out RELOCO_LIFETIMEBOUND) const noexcept {
    std::size_t n = 0;
    const auto slowest = static_cast<std::uint32_t>((Msrs::read(0xC001'0061) >> 4) & 7);
    for (std::uint32_t i = slowest + 1; i-- > 0 && n < out.size();) { // state 0 is the fastest
      const std::uint32_t khz = khz_of(Msrs::read(0xC001'0064 + i));
      if (khz != 0 && (n == 0 || khz > out[n - 1].khz))
        out[n++] = power::operating_point{khz};
    }
    return out.first(n);
  }
  [[nodiscard]] reloco::result<void> set(const power::operating_point &p) const noexcept {
    for (std::uint32_t i = 0; i < 8; ++i)
      if (khz_of(Msrs::read(0xC001'0064 + i)) == p.khz) {
        Msrs::write(0xC001'0062, i);
        return {};
      }
    return reloco::unexpected(reloco::error::not_found);
  }

private:
  /** 0 if the state is not enabled. */
  [[nodiscard]] static constexpr std::uint32_t khz_of(std::uint64_t definition) noexcept {
    const auto multiplier = static_cast<std::uint32_t>(definition & 0xFF);
    const auto divisor = static_cast<std::uint32_t>((definition >> 8) & 0x3F); // in eighths
    return (definition >> 63) == 0 || divisor == 0 ? 0 : multiplier * 200'000 / divisor;
  }
};

} // namespace structo::arch::x86
