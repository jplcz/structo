// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file fdt_power.hpp
 * @brief What a device tree says about power: the operating points and idle states of the CPUs, and the temperatures
 * of thermal zones, for `cpu_frequency.hpp`, `cpu_idle.hpp` and `thermal.hpp`. All in single passes over the blob,
 * without an index.
 *
 * @code
 * namespace power = structo::power;
 * reloco::array<power::operating_point, 16> point_storage;
 * reloco::array<power::idle_state, 8> state_storage;
 * RELOCO_ASSIGN_OR_RETURN(const auto cpu, power::read_cpu_power(reader, hw_id));
 * RELOCO_ASSIGN_OR_RETURN(const auto points, power::read_operating_points(reader, cpu.operating_points,
 * point_storage)); RELOCO_ASSIGN_OR_RETURN(const auto states, power::read_idle_states(reader, cpu.idle_states,
 * state_storage));
 * @endcode
 */

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <structo/fdt_reader.hpp>
#include <structo/power/cpu_frequency.hpp>
#include <structo/power/cpu_idle.hpp>
#include <structo/power/thermal.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::power {

/** @brief What the node of a CPU refers to. */
struct RELOCO_POINTER cpu_power {
  std::uint32_t operating_points = 0;          ///< A phandle (`operating-points-v2`), or 0.
  reloco::span<const std::byte> idle_states{}; ///< Phandles (`cpu-idle-states`).
};

namespace detail {

[[nodiscard]] inline reloco::string_view fdt_base_name(reloco::string_view name RELOCO_LIFETIMEBOUND) noexcept {
  const std::size_t at = name.find('@');
  return at == reloco::string_view::npos ? name : name.substr(0, at);
}

/** All that is in one node, in the blob's order. */
class RELOCO_POINTER fdt_node_walk {
public:
  /** @param reader At its start. @param which The number of the node, counted from the root's 0. */
  explicit fdt_node_walk(const fdt::fdt_reader &reader, std::size_t which) noexcept
      : reader_(reader), before_(which) {}

  /** @brief Goes on. False at the end of the node. */
  [[nodiscard]] RELOCO_NOINLINE reloco::result<bool> next() noexcept {
    while (auto item = reader_.next()) {
      if (!*item)
        return reloco::unexpected(item->error());
      event_ = **item;
      const bool begins = event_.kind == fdt::fdt_event_kind::begin_node;
      if (!inside_) {
        inside_ = begins && before_-- == 0;
        continue;
      }
      if (event_.kind == fdt::fdt_event_kind::end_node) {
        if (open_ == 0)
          return false;
        --open_;
      }
      depth_ = open_;
      open_ += begins ? 1 : 0;
      return true;
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  [[nodiscard]] const fdt::fdt_property_view &prop() const noexcept RELOCO_LIFETIMEBOUND { return event_.prop; }
  [[nodiscard]] reloco::string_view node_name() const noexcept RELOCO_LIFETIMEBOUND { return event_.node_name; }
  /** Of the node's properties, and of the begin and end of its children, @p depth is 0; one deeper it is 1. */
  [[nodiscard]] bool is_property(unsigned depth) const noexcept {
    return depth_ == depth && event_.kind == fdt::fdt_event_kind::property;
  }
  [[nodiscard]] bool begins(unsigned depth) const noexcept {
    return depth_ == depth && event_.kind == fdt::fdt_event_kind::begin_node;
  }
  [[nodiscard]] bool ends(unsigned depth) const noexcept {
    return depth_ == depth && event_.kind == fdt::fdt_event_kind::end_node;
  }

private:
  fdt::fdt_reader reader_;
  fdt::fdt_event event_{};
  std::size_t before_;
  unsigned depth_ = 0;
  unsigned open_ = 0;
  bool inside_ = false;
};

/** The number of the node with this phandle. */
[[nodiscard]] RELOCO_NOINLINE inline reloco::result<std::size_t> fdt_node_of(const fdt::fdt_reader &from,
                                                                             std::uint32_t phandle) noexcept {
  // Properties come before children: they belong to the node that began last.
  fdt::fdt_reader reader = from;
  std::size_t nodes = 0;
  while (const auto next = reader.next()) {
    const auto &item = *next;
    if (!item)
      return reloco::unexpected(item.error());
    if (item->kind == fdt::fdt_event_kind::begin_node)
      ++nodes;
    else if (item->kind == fdt::fdt_event_kind::property && nodes != 0 && phandle != 0 &&
             (item->prop.name == "phandle" || item->prop.name == "linux,phandle") &&
             item->prop.try_as_u32().value_or(0) == phandle)
      return nodes - 1;
  }
  return reloco::unexpected(reloco::error::not_found);
}

/** The number of the node @p child in @p parent in the root; @p child may be empty for the parent. */
[[nodiscard]] RELOCO_NOINLINE inline reloco::result<std::size_t>
fdt_node_at(const fdt::fdt_reader &from, reloco::string_view parent, reloco::string_view child) noexcept {
  std::size_t nodes = 0;
  int depth = 0;
  bool in_parent = false;
  fdt::fdt_reader reader = from;
  while (const auto next = reader.next()) {
    const auto &item = *next;
    if (!item)
      return reloco::unexpected(item.error());
    if (item->kind == fdt::fdt_event_kind::end_node) {
      --depth;
    } else if (item->kind == fdt::fdt_event_kind::begin_node) {
      if (depth == 1) {
        in_parent = fdt_base_name(item->node_name) == parent;
        if (in_parent && child.empty())
          return nodes;
      } else if (depth == 2 && in_parent && item->node_name == child) {
        return nodes;
      }
      ++depth;
      ++nodes;
    }
  }
  return reloco::unexpected(reloco::error::not_found);
}

/** The first cells of a property as a number. */
[[nodiscard]] inline std::uint64_t fdt_cells(const fdt::fdt_property_view &p, std::size_t cells) noexcept {
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < cells; ++i)
    v = (v << 32) | fdt::detail::read_u32_at(p.value, i * 4).value_or(0);
  return v;
}

} // namespace detail

/** @brief What the CPU whose `reg` is @p hw_id refers to. `error::not_found` if there is none. */
[[nodiscard]] inline reloco::result<cpu_power> read_cpu_power(fdt::fdt_reader reader RELOCO_LIFETIMEBOUND,
                                                              std::uint64_t hw_id) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const std::size_t cpus, detail::fdt_node_at(reader, "cpus", ""));
  detail::fdt_node_walk walk(reader, cpus);
  cpu_power now;
  std::size_t cells = 1;
  bool found = false;
  for (;;) {
    RELOCO_ASSIGN_OR_RETURN(const bool more, walk.next());
    if (!more)
      return reloco::unexpected(reloco::error::not_found);
    if (walk.is_property(0) && walk.prop().name == "#address-cells") {
      cells = walk.prop().try_as_u32().value_or(1) == 2 ? 2 : 1;
    } else if (walk.begins(0)) {
      now = cpu_power{};
      found = false;
    } else if (walk.ends(0) && found) {
      return now;
    } else if (walk.is_property(1)) {
      if (walk.prop().name == "reg")
        found = walk.prop().value.size() >= cells * 4 && detail::fdt_cells(walk.prop(), cells) == hw_id;
      else if (walk.prop().name == "operating-points-v2")
        now.operating_points = static_cast<std::uint32_t>(detail::fdt_cells(walk.prop(), 1));
      else if (walk.prop().name == "cpu-idle-states")
        now.idle_states = walk.prop().value;
    }
  }
}

/**
 * @brief Reads the table with this phandle (binding `operating-points-v2`) into @p out, the slowest point first.
 * `error::capacity_exceeded` if it does not fit.
 */
[[nodiscard]] inline reloco::result<reloco::span<const operating_point>>
read_operating_points(fdt::fdt_reader reader, std::uint32_t phandle,
                      reloco::span<operating_point> out RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const std::size_t node, detail::fdt_node_of(reader, phandle));
  detail::fdt_node_walk walk(reader, node);
  std::size_t n = 0;
  operating_point p;
  bool usable = true;
  for (;;) {
    RELOCO_ASSIGN_OR_RETURN(const bool more, walk.next());
    if (!more)
      return reloco::span<const operating_point>(out.first(n));
    if (walk.begins(0)) {
      p = operating_point{};
      usable = true;
    } else if (walk.is_property(1)) {
      const reloco::string_view name = walk.prop().name;
      if (name == "opp-hz" && walk.prop().value.size() >= 8)
        p.khz = static_cast<std::uint32_t>(detail::fdt_cells(walk.prop(), 2) / 1000);
      else if (name == "opp-microvolt") // the target, perhaps followed by the lowest and the highest
        p.microvolts = static_cast<std::uint32_t>(detail::fdt_cells(walk.prop(), 1));
      else if (name == "opp-microwatt")
        p.milliwatts = static_cast<std::uint32_t>(detail::fdt_cells(walk.prop(), 1) / 1000);
      else if (name == "status")
        usable = usable && walk.prop().try_as_string().value_or("") == "okay";
      else if (name == "turbo-mode") // only for a short time: not for a governor that does not know that
        usable = false;
    } else if (walk.ends(0) && usable && p.khz != 0) {
      if (n == out.size())
        return reloco::unexpected(reloco::error::capacity_exceeded);
      std::size_t at = n++;
      for (; at > 0 && out[at - 1].khz > p.khz; --at)
        out[at] = out[at - 1];
      out[at] = p;
    }
  }
}

namespace detail {
/** False: the state is not to be used. */
[[nodiscard]] RELOCO_NOINLINE inline reloco::result<bool> read_idle_state(fdt::fdt_reader reader, std::size_t node,
                                                                          idle_state &s) noexcept {
  fdt_node_walk walk(reader, node);
  std::uint64_t enter_and_exit_us = 0, wakeup_us = 0;
  bool usable = true;
  for (;;) {
    RELOCO_ASSIGN_OR_RETURN(const bool more, walk.next());
    if (!more)
      break;
    if (!walk.is_property(0))
      continue;
    const reloco::string_view name = walk.prop().name;
    const auto number = static_cast<std::uint32_t>(fdt_cells(walk.prop(), 1));
    if (name == "entry-latency-us" || name == "exit-latency-us") {
      enter_and_exit_us += number;
    } else if (name == "wakeup-latency-us") {
      wakeup_us = number;
    } else if (name == "min-residency-us") {
      s.target_residency_ns = std::uint64_t{number} * 1000;
    } else if (name == "local-timer-stop") {
      s.stops_timer = true;
    } else if (name == "arm,psci-suspend-param") {
      s.parameter = number;
      s.loses_context = (number & (1U << 16)) != 0;
    } else if (name == "riscv,sbi-suspend-param") {
      s.parameter = number;
      s.loses_context = (number & (1U << 31)) != 0;
    } else if (name == "status") {
      usable = walk.prop().try_as_string().value_or("") == "okay";
    }
  }
  s.exit_latency_ns = (wakeup_us != 0 ? wakeup_us : enter_and_exit_us) * 1000;
  return usable;
}
} // namespace detail

/**
 * @brief Reads the idle states (bindings `arm,idle-state` and `riscv,idle-state`) that @p phandles lists into @p out,
 * after number 0, which is WFI. The others have no names. `error::capacity_exceeded` if they do not fit.
 */
[[nodiscard]] inline reloco::result<reloco::span<const idle_state>>
read_idle_states(fdt::fdt_reader reader, reloco::span<const std::byte> phandles,
                 reloco::span<idle_state> out RELOCO_LIFETIMEBOUND) noexcept {
  if (out.size() < 1 + phandles.size() / 4)
    return reloco::unexpected(reloco::error::capacity_exceeded);
  out[0] = idle_state{"wfi", 1'000, 1'000};
  std::size_t n = 1;
  for (std::size_t at = 0; at + 4 <= phandles.size(); at += 4) {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t phandle, fdt::detail::read_u32_at(phandles, at));
    RELOCO_ASSIGN_OR_RETURN(const std::size_t node, detail::fdt_node_of(reader, phandle));
    out[n] = idle_state{};
    RELOCO_ASSIGN_OR_RETURN(const bool usable, detail::read_idle_state(reader, node, out[n]));
    n += usable ? 1 : 0;
  }
  return reloco::span<const idle_state>(out.first(n));
}

/** @brief A thermal zone's trips and how often to measure. */
struct RELOCO_POINTER fdt_thermal_zone {
  reloco::span<const thermal_trip> trips{};
  thermal_options options{};
};

/** @brief Reads `/thermal-zones/<name>` into @p out. `error::capacity_exceeded` if it does not fit. */
[[nodiscard]] inline reloco::result<fdt_thermal_zone>
read_thermal_zone(fdt::fdt_reader reader, reloco::string_view name,
                  reloco::span<thermal_trip> out RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const std::size_t node, detail::fdt_node_at(reader, "thermal-zones", name));
  detail::fdt_node_walk walk(reader, node);
  std::size_t n = 0;
  thermal_options options;
  thermal_trip t;
  bool in_trips = false;
  for (;;) {
    RELOCO_ASSIGN_OR_RETURN(const bool more, walk.next());
    if (!more)
      return fdt_thermal_zone{out.first(n), options};
    if (walk.begins(0)) {
      in_trips = walk.node_name() == "trips";
    } else if (walk.is_property(0)) { // a delay of 0: interrupts tell, but here somebody has to look
      const auto number = static_cast<std::uint32_t>(detail::fdt_cells(walk.prop(), 1));
      if (walk.prop().name == "polling-delay" && number != 0)
        options.poll_ms = number;
      else if (walk.prop().name == "polling-delay-passive" && number != 0)
        options.hot_poll_ms = number;
    } else if (in_trips && walk.begins(1)) {
      t = thermal_trip{};
    } else if (in_trips && walk.is_property(2)) {
      const auto number = static_cast<std::int32_t>(detail::fdt_cells(walk.prop(), 1));
      if (walk.prop().name == "temperature") {
        t.millicelsius = number;
      } else if (walk.prop().name == "hysteresis") {
        t.hysteresis = number;
      } else if (walk.prop().name == "type") {
        const reloco::string_view kind = walk.prop().try_as_string().value_or("");
        t.kind = kind == "critical" ? trip_kind::critical
                 : kind == "hot"    ? trip_kind::hot
                 : kind == "active" ? trip_kind::active
                                    : trip_kind::passive;
      }
    } else if (in_trips && walk.ends(1)) {
      if (n == out.size())
        return reloco::unexpected(reloco::error::capacity_exceeded);
      out[n++] = t;
    }
  }
}

} // namespace structo::power
