// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board_arm.hpp
 * @brief Idle states and the second CPU of a virt board with AArch64 or 32-bit Arm CPUs, through PSCI. The virtual
 * timer wakes the CPU; its interrupt stays masked in the CPU.
 */

#include "platform.hpp"

#include <structo/arch/arm/psci_client.hpp>
#include <structo/power/cpu_idle.hpp>

#include <reloco/array.hpp>

#include <cstdint>

extern "C" {
void second_entry();
extern unsigned char __irq_stack_top[];
void gic_test_interrupt(int) { platform::exit(3); }
int raise(int) { platform::exit(5); } // libgcc: a division by zero
void test_non_secure_main() {}
}

namespace board {

using psci = structo::arch::arm::psci_client<structo::arch::arm::hvc_conduit>;

inline volatile std::uint32_t &gic(std::uintptr_t offset) noexcept {
  return *reinterpret_cast<volatile std::uint32_t *>(0x0800'0000 + offset);
}
inline bool begin(unsigned long) noexcept {
  gic(0x100) = 1u << 27; // the virtual timer's interrupt
  gic(0x000) = 1;
  gic(0x1'0004) = 0xFF; // the CPU interface: all priorities
  gic(0x1'0000) = 1;
  return psci::version().major >= 1 && psci::has(psci::function::cpu_suspend) &&
         !psci::has(static_cast<psci::function>(0x1F));
}

inline std::uint64_t now_us() noexcept { return platform::counter() / (platform::frequency() / 1'000'000); }
inline void wake_in(std::uint32_t us) noexcept {
  platform::vtimer_start(us * static_cast<std::uint32_t>(platform::frequency() / 1'000'000));
}
inline void woke() noexcept { platform::vtimer_stop(); }

inline constexpr reloco::array<structo::power::idle_state, 2> known{
    {{"wfi", 1'000, 1'000}, {"PSCI standby", 10'000, 200'000, 0x0000'0001}}};
inline reloco::span<const structo::power::idle_state> states() noexcept { return known; }
inline bool enter(const structo::power::idle_state &s) noexcept {
  asm volatile("dsb sy" ::: "memory");
  if (s.parameter != 0)
    return psci::cpu_suspend(s.parameter).has_value();
  asm volatile("wfi" ::: "memory");
  return true;
}

inline bool start_second() noexcept {
  return psci::affinity_info(1).value_or(structo::arch::arm::psci_affinity_state::on) ==
             structo::arch::arm::psci_affinity_state::off &&
         psci::cpu_on(1, reinterpret_cast<std::uintptr_t>(&second_entry),
                      reinterpret_cast<std::uintptr_t>(&__irq_stack_top[0]))
             .has_value();
}
inline void stop_this() noexcept { (void)psci::cpu_off(); }
inline bool second_is_off() noexcept {
  return psci::affinity_info(1).value_or(structo::arch::arm::psci_affinity_state::on) ==
         structo::arch::arm::psci_affinity_state::off;
}
inline void power_off() noexcept { psci::system_off(); }

} // namespace board
