// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file cpu_frequency.hpp
 * @brief How fast a CPU has to run: `structo::power::busy_tracker` measures how much there is to do, and
 * `cpu_frequency<Driver>` picks the slowest operating point that is enough, within the limits of others (such as
 * `thermal.hpp`).
 *
 * @code
 * // Per CPU. In the scheduler, or in the idle loop:
 * cpu.busy.enter_idle(now_ns());
 * wait_for_interrupt();
 * cpu.busy.leave_idle(now_ns());
 *
 * // Per clock domain. From a timer tick, every few milliseconds, with the busiest CPU of the domain:
 * const reloco::array<operating_point, 3> points{{{600'000, 800'000}, {1'200'000, 950'000}, {1'800'000, 1'150'000}}};
 * structo::power::voltage_scaled_clock supply(cpu_clock, core_regulator); // or an x86 P-state driver, or your own
 * structo::power::cpu_frequency domain(points, supply);
 * RELOCO_RETURN_IF_ERROR(domain.start());
 * if (domain.update(now_ns(), busiest.utilization(now_ns())).value_or(false))
 *   for (each_cpu &c : cpus)
 *     c.busy.set_speed(now_ns(), domain.speed());
 * @endcode
 *
 * Times are nanoseconds of any clock that does not stop. Utilization is in 1/1024 of what the CPU can do at its
 * highest speed: a CPU that is busy all the time at half its speed has 512.
 */

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace structo::power {

/** @brief Full utilization, and full speed. */
inline constexpr std::uint32_t full_scale = 1024;

/** @brief A speed that the hardware can run at. */
struct operating_point {
  std::uint32_t khz = 0;
  std::uint32_t microvolts = 0; ///< 0 if the driver knows.
  std::uint32_t milliwatts = 0; ///< When busy; 0 if unknown.
};

/** @brief How busy one CPU is: the larger of the last window and an average of some. Not shared between CPUs. */
class busy_tracker {
public:
  /** @param window_ns Shorter: reacts faster. Longer: changes less often. */
  explicit constexpr busy_tracker(std::uint64_t now_ns = 0, std::uint32_t window_ns = 8'000'000) noexcept
      : window_ns_(window_ns == 0 ? 1 : window_ns), start_(now_ns), last_(now_ns) {}

  constexpr void enter_idle(std::uint64_t now_ns) noexcept {
    advance(now_ns);
    busy_ = false;
  }
  constexpr void leave_idle(std::uint64_t now_ns) noexcept {
    advance(now_ns);
    busy_ = true;
  }
  /** @brief The CPU runs at @p speed from now on, in 1/1024 of its highest one. */
  constexpr void set_speed(std::uint64_t now_ns, std::uint32_t speed) noexcept {
    advance(now_ns);
    speed_ = speed < full_scale ? speed : full_scale;
  }
  /** @brief 0 to 1024. */
  [[nodiscard]] constexpr std::uint32_t utilization(std::uint64_t now_ns) noexcept {
    advance(now_ns);
    return last_window_ > average_ ? last_window_ : average_;
  }

private:
  constexpr void advance(std::uint64_t now_ns) noexcept {
    if (now_ns <= last_)
      return; // clocks of two CPUs may differ a little
    while (now_ns - start_ >= window_ns_) {
      const std::uint64_t end = start_ + window_ns_;
      add(end - last_);
      last_window_ = static_cast<std::uint32_t>(work_ / window_ns_);
      average_ = (average_ * 3 + last_window_ + 2) / 4;
      work_ = 0;
      last_ = start_ = end;
      const std::uint64_t windows = (now_ns - start_) / window_ns_;
      if (windows > 32) { // a long sleep, or a long run: the average has arrived
        last_window_ = average_ = busy_ ? speed_ : 0;
        last_ = start_ += windows * window_ns_;
      }
    }
    add(now_ns - last_);
    last_ = now_ns;
  }
  constexpr void add(std::uint64_t ns) noexcept { work_ += busy_ ? ns * speed_ : 0; }

  std::uint32_t window_ns_;
  std::uint64_t start_; ///< Of the window.
  std::uint64_t last_;
  std::uint64_t work_ = 0; ///< In this window: nanoseconds times speed.
  std::uint32_t speed_ = full_scale;
  std::uint32_t last_window_ = 0;
  std::uint32_t average_ = 0;
  bool busy_ = true;
};

struct cpu_frequency_options {
  std::uint32_t headroom = 1280;             ///< In 1/1024: 25% more speed than what is used now.
  std::uint32_t raise_delay_ns = 500'000;    ///< Between a change and a rise.
  std::uint32_t lower_delay_ns = 20'000'000; ///< For how long less has to be enough before the speed falls.
};

/**
 * @brief The speed of one clock domain.
 *
 * `start` and `update` are for one CPU at a time; `limit` and the rest can be used from anywhere.
 * @tparam Driver Has `result<void> set(const operating_point &) const noexcept`, which returns when the CPU runs at
 * that speed, or at least when it is safe to ask for another.
 */
template <typename Driver> class RELOCO_POINTER cpu_frequency {
public:
  /** @param points In order of their speed, the slowest first. */
  cpu_frequency(reloco::span<const operating_point> points RELOCO_LIFETIMEBOUND,
                const Driver &driver RELOCO_LIFETIMEBOUND, const cpu_frequency_options &options = {}) noexcept
      : points_(points), driver_(driver), options_(options), highest_(points.empty() ? 0 : points.size() - 1) {}
  cpu_frequency(const cpu_frequency &) = delete;
  cpu_frequency &operator=(const cpu_frequency &) = delete;

  /** @brief Goes to the highest speed allowed. `error::invalid_argument` if the points are none or not in order. */
  [[nodiscard]] reloco::result<void> start() noexcept {
    if (points_.empty())
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::size_t i = 0; i < points_.size(); ++i)
      if (points_[i].khz <= (i == 0 ? 0 : points_[i - 1].khz))
        return reloco::unexpected(reloco::error::invalid_argument);
    return change(highest_.load(std::memory_order_relaxed), 0);
  }

  /** @brief Looks whether the speed fits @p utilization (see `busy_tracker`) and the limits. True if it was changed. */
  [[nodiscard]] reloco::result<bool> update(std::uint64_t now_ns, std::uint32_t utilization) noexcept {
    if (!started_)
      return reloco::unexpected(reloco::error::not_initialized);
    const std::size_t highest = highest_.load(std::memory_order_relaxed);
    std::size_t lowest = lowest_.load(std::memory_order_relaxed);
    lowest = lowest < highest ? lowest : highest;
    const std::uint64_t need =
        (std::uint64_t{points_[points_.size() - 1].khz} * utilization / full_scale) * options_.headroom / full_scale;
    std::size_t want = lowest;
    while (want < highest && points_[want].khz < need)
      ++want;
    const std::size_t now = current_.load(std::memory_order_relaxed);
    if (want >= now)
      enough_since_ = now_ns;
    if (want == now)
      return false;
    if (now <= highest) { // else it is too fast for somebody: at once
      if (want > now && now >= lowest && now_ns - changed_ < options_.raise_delay_ns)
        return false;
      if (want < now && now_ns - enough_since_ < options_.lower_delay_ns)
        return false;
    }
    RELOCO_RETURN_IF_ERROR(change(want, now_ns));
    return true;
  }

  /** @brief Allows no point above number @p highest, from the next `update` on. For cooling. */
  void limit(std::size_t highest) const noexcept {
    if (!points_.empty())
      highest_.store(highest < points_.size() ? highest : points_.size() - 1, std::memory_order_relaxed);
  }
  /** @brief Allows no point below number @p lowest, unless `limit` is lower. For a deadline or an input event. */
  void require(std::size_t lowest) const noexcept {
    if (!points_.empty())
      lowest_.store(lowest < points_.size() ? lowest : points_.size() - 1, std::memory_order_relaxed);
  }

  [[nodiscard]] reloco::span<const operating_point> points() const noexcept RELOCO_LIFETIMEBOUND { return points_; }
  /** @brief The number of the point that was set last. */
  [[nodiscard]] std::size_t current() const noexcept { return current_.load(std::memory_order_relaxed); }
  /** @brief Its speed in 1/1024 of the highest one, for `busy_tracker::set_speed`. */
  [[nodiscard]] std::uint32_t speed() const noexcept {
    if (points_.empty())
      return full_scale;
    return static_cast<std::uint32_t>(std::uint64_t{points_[current()].khz} * full_scale /
                                      points_[points_.size() - 1].khz);
  }

private:
  [[nodiscard]] reloco::result<void> change(std::size_t to, std::uint64_t now_ns) noexcept {
    RELOCO_RETURN_IF_ERROR(driver_.set(points_[to]));
    current_.store(to, std::memory_order_relaxed);
    changed_ = enough_since_ = now_ns;
    started_ = true;
    return {};
  }

  reloco::span<const operating_point> points_;
  const Driver &driver_;
  cpu_frequency_options options_;
  mutable std::atomic<std::size_t> highest_;
  mutable std::atomic<std::size_t> lowest_{0};
  std::atomic<std::size_t> current_{0};
  std::uint64_t changed_ = 0;
  std::uint64_t enough_since_ = 0;
  bool started_ = false;
};

/**
 * @brief A driver for `cpu_frequency` out of a clock and a regulator, as boards with Arm and RISC-V CPUs have them.
 * The voltage rises before the clock and falls after it.
 * @tparam Clock Has `result<void> set_rate_khz(std::uint32_t) const noexcept`.
 * @tparam Regulator Has `result<void> set_microvolts(std::uint32_t) const noexcept`, which returns when the voltage is
 * there.
 */
template <typename Clock, typename Regulator> class RELOCO_POINTER voltage_scaled_clock {
public:
  voltage_scaled_clock(const Clock &clock RELOCO_LIFETIMEBOUND,
                       const Regulator &regulator RELOCO_LIFETIMEBOUND) noexcept
      : clock_(clock), regulator_(regulator) {}

  /** @brief After an error the voltage is still enough for the clock. */
  [[nodiscard]] reloco::result<void> set(const operating_point &p) const noexcept {
    const std::uint32_t volts = microvolts_.load(std::memory_order_relaxed);
    if (p.microvolts > volts) { // and the first time, when it is not known
      RELOCO_RETURN_IF_ERROR(regulator_.set_microvolts(p.microvolts));
      microvolts_.store(p.microvolts, std::memory_order_relaxed);
    }
    RELOCO_RETURN_IF_ERROR(clock_.set_rate_khz(p.khz));
    if (p.microvolts != 0 && p.microvolts < volts) {
      RELOCO_RETURN_IF_ERROR(regulator_.set_microvolts(p.microvolts));
      microvolts_.store(p.microvolts, std::memory_order_relaxed);
    }
    return {};
  }

private:
  const Clock &clock_;
  const Regulator &regulator_;
  mutable std::atomic<std::uint32_t> microvolts_{0};
};

} // namespace structo::power
