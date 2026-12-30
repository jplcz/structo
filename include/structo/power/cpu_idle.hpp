// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file cpu_idle.hpp
 * @brief `structo::power::idle_governor`: how deep a CPU with nothing to do should sleep.
 *
 * Deep idle states save more, but take longer to enter and leave, and pay off only if the CPU stays in them for a
 * while. When the next timer expires is known; whether an interrupt comes before that is not. The governor counts how
 * often one did, and prefers a shallower state while that is usual.
 *
 * @code
 * // The states of the CPU, from the device tree (fdt_power.hpp), CPUID (arch/x86/idle.hpp) or the board's manual:
 * constexpr reloco::array<structo::power::idle_state, 3> states{{
 *     {"wfi", 1'000, 1'000},
 *     {"retention", 30'000, 100'000, 0x0000'0001},
 *     {"power-down", 800'000, 3'000'000, 0x0101'0000, true, true}}};
 *
 * // The idle loop of each CPU, with its own governor:
 * structo::irq_guard<> off;
 * const std::uint64_t before = now_ns();
 * const std::size_t s = governor.select(states, next_timer_ns() - before, latency_limit_ns());
 * enter(states[s]); // returns when an interrupt is pending, whether or not they are masked
 * governor.record(now_ns() - before);
 * @endcode
 *
 * How to enter a state depends on the CPU: `arch/arm/psci_client.hpp` (`cpu_suspend`), `riscv::sbi::client`
 * (`hart_suspend`), `arch/x86/idle.hpp` (MWAIT).
 */

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::power {

struct idle_state {
  reloco::string_view name{};
  std::uint64_t exit_latency_ns = 0;     ///< From the interrupt until its handler runs.
  std::uint64_t target_residency_ns = 0; ///< Shorter stays cost more than the state before.
  std::uint32_t parameter = 0; ///< For who enters it: a PSCI `power_state`, an SBI suspend type, an MWAIT hint.
  bool stops_timer = false;    ///< The CPU's own timer does not wake it up: another one has to.
  bool loses_context = false;  ///< Registers are gone: execution goes on at an entry point.
};

/** @brief Chooses the idle states of one CPU; not shared between CPUs. */
template <std::size_t MaxStates = 10> class idle_governor {
public:
  static constexpr std::uint64_t no_limit = ~std::uint64_t{0};

  /**
   * @brief The number of the state to enter; 0, the shallowest, is always allowed.
   * @param states In order of their depth; only the first `MaxStates` are used.
   * @param until_timer_ns Until the next timer expires.
   * @param latency_limit_ns The longest `exit_latency_ns` that is acceptable now.
   */
  [[nodiscard]] constexpr std::size_t select(reloco::span<const idle_state> states, std::uint64_t until_timer_ns,
                                             std::uint64_t latency_limit_ns = no_limit) noexcept {
    count_ = states.size() < MaxStates ? states.size() : MaxStates;
    for (std::size_t i = 0; i < count_; ++i)
      residency_[i] = states[i].target_residency_ns;
    timer_bin_ = bin(until_timer_ns);

    // Wakeups before the timer: were most of late too early for the state that would fit?
    std::uint32_t early = 0, enough = 0;
    for (std::size_t i = 0; i < count_; ++i)
      (i < timer_bin_ ? early : enough) += i < timer_bin_ ? early_[i] : early_[i] + on_time_[i];
    std::size_t best = timer_bin_;
    if (early > enough) {
      std::uint32_t deeper = 0; // the deepest one that at least half of the early wakeups left time for
      while (best > 0 && deeper * 2 < early)
        deeper += early_[--best];
    }
    while (best > 0 && (states[best].exit_latency_ns > latency_limit_ns))
      --best;
    return best;
  }

  /** @brief How long the sleep was. */
  constexpr void record(std::uint64_t slept_ns) noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
      early_[i] -= early_[i] >> decay;
      on_time_[i] -= on_time_[i] >> decay;
    }
    if (count_ == 0)
      return;
    const std::size_t woke = bin(slept_ns);
    if (woke >= timer_bin_)
      on_time_[timer_bin_] += unit;
    else
      early_[woke] += unit;
  }

private:
  static constexpr unsigned decay = 3;
  static constexpr std::uint32_t unit = 1024;

  /** The deepest state that a sleep of this length is worth. */
  [[nodiscard]] constexpr std::size_t bin(std::uint64_t ns) const noexcept {
    std::size_t i = 0;
    while (i + 1 < count_ && residency_[i + 1] <= ns)
      ++i;
    return i;
  }

  std::size_t count_ = 0;
  std::size_t timer_bin_ = 0;
  reloco::array<std::uint64_t, MaxStates> residency_{};
  reloco::array<std::uint32_t, MaxStates> early_{};   ///< Something else than the timer woke the CPU up.
  reloco::array<std::uint32_t, MaxStates> on_time_{}; ///< It slept about as long as expected.
};

} // namespace structo::power
