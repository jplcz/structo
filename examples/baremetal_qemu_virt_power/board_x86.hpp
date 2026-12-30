// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board_x86.hpp
 * @brief Idle states of an i386 or x86-64 PC: MWAIT if the CPU has it, or HLT. The local APIC's timer, which counts
 * nanoseconds on QEMU, wakes the CPU.
 */

#include "platform.hpp"

#include <structo/arch/x86/idle.hpp>
#include <structo/power/cpu_idle.hpp>

#include <reloco/array.hpp>

#include <atomic>
#include <cstdint>

extern "C" {
void trap(unsigned long vector, void *) {
  if (vector != 0x40)
    platform::exit(4);
  platform::end_of_interrupt();
}
}

namespace board {

inline std::uint64_t counter() noexcept {
  std::uint32_t low, high;
  asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high));
  return low | (std::uint64_t{high} << 32);
}
inline std::uint64_t per_us = 1;
inline std::uint64_t now_us() noexcept { return counter() / per_us; }
inline void wake_in(std::uint32_t us) noexcept {
  platform::apic(0x3E0) = 0xB;  // divided by 1
  platform::apic(0x320) = 0x40; // one shot, vector 0x40
  platform::apic(0x380) = us * 1000;
}
inline void woke() noexcept {
  asm volatile("sti; nop; cli" ::: "memory"); // takes the interrupt
  platform::apic(0x380) = 0;
}

inline reloco::array<structo::power::idle_state, 8> storage{};
inline reloco::span<const structo::power::idle_state> found{};
inline bool begin(unsigned long) noexcept {
  platform::begin_cpu();
  // How far both clocks get in some 20 ms. The timer is read between two readings of the counter that are close to each
  // other, so it does not matter when the host stops this machine for a while.
  struct instant {
    std::uint64_t counter;
    std::uint32_t left;
  };
  const auto now = []() noexcept {
    instant best{0, 0};
    std::uint64_t shortest = ~std::uint64_t{0};
    for (int i = 0; i < 50; ++i) {
      const std::uint64_t before = counter();
      const std::uint32_t left = platform::apic(0x390);
      const std::uint64_t after = counter();
      if (after - before < shortest) {
        shortest = after - before;
        best = {before + shortest / 2, left};
      }
    }
    return best;
  };
  wake_in(1'000'000);
  const instant from = now();
  while (platform::apic(0x390) > 980'000'000) {
  }
  const instant to = now();
  if (to.left == 0)
    return false;
  per_us = (to.counter - from.counter) * 1000 / (from.left - to.left);
  woke();
  found = structo::arch::x86::mwait_states(structo::arch::x86::read_mwait_leaf(), storage);
  if (found.empty()) {
    storage[0] = {"hlt", 1'000, 1'000};
    found = storage.as_span().first(1);
  }
  return per_us > 10;
}
inline reloco::span<const structo::power::idle_state> states() noexcept { return found; }

inline const std::atomic<std::uint32_t> need_resched{0};
inline bool enter(const structo::power::idle_state &s) noexcept {
  if (s.name == "hlt") {
    asm volatile("sti; hlt; cli" ::: "memory");
    return true;
  }
  // Other things than an interrupt may end the wait: with KVM, those of the host do, often if it is busy.
  while (platform::apic(0x390) != 0)
    structo::arch::x86::mwait(s.parameter, need_resched);
  return true;
}

// platform::start_cpu starts the second CPU: nothing here is about that.
inline bool start_second() noexcept {
  platform::start_cpu(1);
  return true;
}
inline void stop_this() noexcept {
  for (;;)
    asm volatile("cli; hlt");
}
inline bool second_is_off() noexcept { return true; }
inline void power_off() noexcept { platform::exit(0); }

} // namespace board
