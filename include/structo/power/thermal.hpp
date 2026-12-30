// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file thermal.hpp
 * @brief `structo::power::thermal_zone`: keeps a part of the machine below the temperatures that its maker allows.
 *
 * @code
 * using structo::power::trip_kind;
 * constexpr reloco::array<structo::power::thermal_trip, 3> trips{{
 *     {85'000, 2'000, trip_kind::passive}, {95'000, 2'000, trip_kind::hot}, {105'000, 0, trip_kind::critical}}};
 * structo::power::thermal_zone zone(trips, cpu_domain.points().size() - 1);
 *
 * // Every `zone.poll_ms()`:
 * const auto state = zone.update(sensor_millicelsius());
 * if (state.critical)
 *   power_off();
 * cpu_domain.limit(cpu_domain.points().size() - 1 - state.level); // the higher the level, the slower
 * @endcode
 */

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::power {

enum class trip_kind : std::uint8_t {
  active,   ///< Turn on a fan. Cools like `passive` here.
  passive,  ///< Slow down.
  hot,      ///< Tell somebody.
  critical, ///< Turn off before damage is done.
};

struct thermal_trip {
  std::int32_t millicelsius = 0;
  std::int32_t hysteresis = 0; ///< So much below it is over.
  trip_kind kind = trip_kind::passive;
};

struct thermal_state {
  std::size_t level = 0; ///< Of cooling: 0 is none.
  bool hot = false;
  bool critical = false; ///< Stays set.
};

struct thermal_options {
  std::int32_t emergency = 10'000; ///< So much above a trip, all the cooling there is.
  std::uint32_t poll_ms = 1000;    ///< When nothing is the matter.
  std::uint32_t hot_poll_ms = 100;
};

/**
 * @brief One temperature sensor and its limits. While it is above a passive or active trip and does not fall, there
 * is more cooling with every `update`; below the trip less, step by step. Use it from one thread.
 */
class RELOCO_POINTER thermal_zone {
public:
  /** @param highest_level The most cooling: for a frequency domain, the number of its points minus 1. */
  constexpr thermal_zone(reloco::span<const thermal_trip> trips RELOCO_LIFETIMEBOUND, std::size_t highest_level,
                         const thermal_options &options = {}) noexcept
      : trips_(trips), highest_level_(highest_level), options_(options) {}

  /** @brief Takes a measurement. A sensor that fails should be reported as one that is hot. */
  constexpr const thermal_state &update(std::int32_t millicelsius) noexcept RELOCO_LIFETIMEBOUND {
    bool above = false, near = false, emergency = false, hot = false;
    for (std::size_t i = 0; i < trips_.size(); ++i) {
      const thermal_trip &t = trips_[i];
      const bool reached = millicelsius >= t.millicelsius;
      // In between: once it was reached, it lasts until the temperature is below the hysteresis.
      const bool lasts = !reached && millicelsius > t.millicelsius - t.hysteresis;
      if (t.kind == trip_kind::critical) {
        state_.critical = state_.critical || reached;
      } else if (t.kind == trip_kind::hot) {
        hot = hot || reached || (lasts && state_.hot);
      } else {
        above = above || reached;
        near = near || lasts;
        emergency = emergency || millicelsius - t.millicelsius >= options_.emergency;
      }
    }
    state_.hot = hot;
    if (emergency || state_.critical)
      state_.level = highest_level_;
    else if (above && (!measured_ || millicelsius >= last_) && state_.level < highest_level_)
      ++state_.level;
    else if (!above && !near && state_.level > 0)
      --state_.level;
    last_ = millicelsius;
    measured_ = true;
    return state_;
  }

  [[nodiscard]] constexpr const thermal_state &state() const noexcept RELOCO_LIFETIMEBOUND { return state_; }
  /** @brief When to measure again. */
  [[nodiscard]] constexpr std::uint32_t poll_ms() const noexcept {
    return state_.level != 0 || state_.hot ? options_.hot_poll_ms : options_.poll_ms;
  }

private:
  reloco::span<const thermal_trip> trips_;
  std::size_t highest_level_;
  thermal_options options_;
  thermal_state state_{};
  std::int32_t last_ = 0;
  bool measured_ = false;
};

} // namespace structo::power
