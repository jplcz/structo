// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file idle.hpp
 * @brief The idle states of x86 CPUs: which there are (`mwait_states`), and how to enter them (`mwait`).
 *
 * @code
 * reloco::array<structo::power::idle_state, 8> storage;
 * const auto states = structo::arch::x86::mwait_states(structo::arch::x86::read_mwait_leaf(), storage);
 * // In the idle loop (power/cpu_idle.hpp), with interrupts masked:
 * if (states.empty())
 *   halt(); // sti; hlt; cli
 * else
 *   structo::arch::x86::mwait(states[s].parameter, need_resched);
 * @endcode
 */

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/power/cpu_idle.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace structo::arch::x86 {

/** @brief CPUID leaf 5, as registers. All zeros: there is no MWAIT. */
struct mwait_leaf {
  std::uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
};

/**
 * @brief Writes the idle states of @p leaf to @p out: C1, C1E and deeper, one per C-state. No more than fit.
 *
 * CPUID does not say how long they take: the times are those of common CPUs, rather too long than too short, and may
 * be changed. States below C1 can stop the local APIC timer unless the CPU has ARAT (CPUID leaf 6, EAX bit 2).
 */
[[nodiscard]] constexpr reloco::span<power::idle_state>
mwait_states(const mwait_leaf &leaf, reloco::span<power::idle_state> out RELOCO_LIFETIMEBOUND,
             bool timer_always_runs = false) noexcept {
  constexpr reloco::array<power::idle_state, 7> known{{
      {"C1", 2'000, 2'000},
      {"C2", 40'000, 100'000},
      {"C3", 90'000, 270'000},
      {"C4", 140'000, 400'000},
      {"C5", 200'000, 800'000},
      {"C6", 300'000, 1'000'000},
      {"C7", 900'000, 3'000'000},
  }};
  // Interrupts have to end the wait even if they are masked: ECX bits 0 (extensions) and 1.
  if ((leaf.ecx & 3) != 3)
    return out.first(0);
  std::size_t n = 0;
  for (std::uint32_t c = 0; c < known.size() && n < out.size(); ++c) {
    if (((leaf.edx >> ((c + 1) * 4)) & 0xF) == 0)
      continue;
    out[n] = known[c];
    out[n].parameter = c << 4;
    out[n].stops_timer = c != 0 && !timer_always_runs;
    ++n;
  }
  return out.first(n);
}

#if defined(__i386__) || defined(__x86_64__)

[[nodiscard]] inline mwait_leaf read_mwait_leaf() noexcept {
  mwait_leaf r;
  RELOCO_UNSAFE("cpuid writes only the local registers named as outputs") {
    std::uint32_t a = 0, b = 0, c = 0, d = 0;
#if defined(__i386__)
    // EBX may be the PIC register.
#define STRUCTO_DETAIL_CPUID "xchgl %%ebx, %1\n\tcpuid\n\txchgl %%ebx, %1"
#else
#define STRUCTO_DETAIL_CPUID "xchgq %%rbx, %q1\n\tcpuid\n\txchgq %%rbx, %q1"
#endif
    asm volatile(STRUCTO_DETAIL_CPUID : "=a"(a), "=&r"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if ((c & (1U << 3)) == 0) // MONITOR and MWAIT
      return r;
    asm volatile(STRUCTO_DETAIL_CPUID : "=a"(a), "=&r"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    if (a < 5)
      return r;
    asm volatile(STRUCTO_DETAIL_CPUID : "=a"(r.eax), "=&r"(b), "=c"(r.ecx), "=d"(r.edx) : "a"(5), "c"(0));
    r.ebx = b;
#undef STRUCTO_DETAIL_CPUID
  }
  return r;
}

/**
 * @brief Sleeps in the state @p hint until an interrupt is pending or somebody writes @p wake, whose value must be 0
 * for that. Interrupts have to be masked: unmask them afterwards. Privileged (CPL0).
 */
inline void mwait(std::uint32_t hint, const std::atomic<std::uint32_t> &wake) noexcept {
  RELOCO_UNSAFE("monitor and mwait only look at the address of `wake`") {
    asm volatile("monitor" ::"a"(&wake), "c"(0), "d"(0));
    if (wake.load(std::memory_order_acquire) == 0)
      asm volatile("mwait" ::"a"(hint), "c"(1) : "memory");
  }
}

#endif

} // namespace structo::arch::x86
