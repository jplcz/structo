// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file bus.hpp
 * @brief `structo::sim::bus<MaxMaps, MaxFilters>`: a fixed-capacity address-decoding fabric. It maps `device`s
 * into an address space, routes security-tagged transactions to them, and runs a chain of *filters* first -- the hook
 * where access-control models (memory/peripheral protection controllers, firewalls, debug tracers) plug in. A bus is
 * itself mappable as a `device`, so fabrics nest.
 *
 * @code
 * // A filter: allow only secure initiators to the guarded mapping.
 * // t: the transaction (address is absolute); mapping: index returned by try_map().
 * std::size_t guarded = 0;
 * auto secure_only = [&guarded](const structo::sim::txn &t, std::size_t mapping) noexcept {
 *   return mapping != guarded || t.state == structo::sim::security_state::secure;
 * };
 * // Fault hook: called for every transaction that does not end in bus_status::ok.
 * int faults = 0;
 * auto on_fault = [&faults](const structo::sim::txn &, structo::sim::bus_status) noexcept { ++faults; };
 *
 * structo::sim::bus<8, 4> fabric;                       // up to 8 mappings and 4 filters
 * auto slot = fabric.try_map(0x4000'0000, dev.size(), dev);   // dev: structo::sim::device (see device.hpp)
 * // slot->  index of the mapping (0 here)
 * guarded = *slot;
 * (void)fabric.try_add_filter(secure_only);
 * fabric.set_fault_hook(on_fault);
 *
 * // Issue accesses: address, size in bytes (1/2/4/8), initiator security state.
 * auto w = fabric.write(0x4000'0004, 4, 0x1234, structo::sim::security_state::secure);        // bus_status::ok
 * auto r = fabric.read(0x4000'0004, 4, structo::sim::security_state::non_secure);             // r.status == denied
 * @endcode
 */

#include "device.hpp"
#include "sim_types.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Filter: return `true` to let the transaction through, `false` to deny it (`bus_status::denied`). */
using bus_filter_fn = reloco::function_ref<bool(const txn &t, std::size_t mapping)>;

/** @brief Called for every failed transaction (decode error, denial, bad access). */
using bus_fault_fn = reloco::function_ref<void(const txn &t, bus_status status)>;

/** @brief Result of `bus::read`. */
struct bus_read_result {
  bus_status status = bus_status::decode_error;
  std::uint64_t value = 0; ///< Valid only if `status == ok`.
};

/** @brief Address-decoding fabric with `MaxMaps` mappings and `MaxFilters` filters. Not internally synchronized. */
template <std::size_t MaxMaps, std::size_t MaxFilters = 4> class RELOCO_POINTER bus {
  static_assert(MaxMaps >= 1, "bus needs at least one mapping slot");

public:
  /**
   * @brief Maps @p dev at `[base, base + size)`. Returns the mapping index (passed to filters).
   * Fails with `invalid_argument` (empty/unbound device or zero size), `out_of_range` (wrapping range),
   * `already_exists` (overlaps an existing mapping) or `capacity_exceeded`.
   */
  [[nodiscard]] reloco::result<std::size_t> try_map(std::uint64_t base, std::uint64_t size,
                                                    device dev RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    if (size == 0 || !dev)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (size - 1 > UINT64_MAX - base)
      return reloco::unexpected(reloco::error::out_of_range);
    if (map_count_ == MaxMaps)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    const std::uint64_t last = reloco::saturating_sum(base, size - 1);
    for (std::size_t i = 0; i < map_count_; ++i) {
      const std::uint64_t m_last = reloco::saturating_sum(maps_[i].base, maps_[i].size - 1);
      if (base <= m_last && maps_[i].base <= last)
        return reloco::unexpected(reloco::error::already_exists);
    }
    maps_[map_count_] = mapping{base, size, dev};
    return map_count_++;
  }

  /** @brief Convenience: maps @p dev at @p base using the device's own window size. */
  [[nodiscard]] reloco::result<std::size_t> try_map(std::uint64_t base,
                                                    device dev RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    return try_map(base, dev.size(), dev);
  }

  /** @brief Appends a filter (run in insertion order; the first denial wins). `capacity_exceeded` when full. */
  [[nodiscard]] reloco::result<void> try_add_filter(bus_filter_fn fn RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    if (filter_count_ == MaxFilters)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    filters_[filter_count_++] = fn;
    return {};
  }

  /** @brief Installs the fault hook (replacing any previous). */
  void set_fault_hook(bus_fault_fn fn RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept { fault_ = fn; }
  /** @brief Removes the fault hook. */
  void clear_fault_hook() noexcept { fault_.reset(); }

  [[nodiscard]] std::size_t mapping_count() const noexcept { return map_count_; }

  /** @brief Index of the mapping containing @p address, or `not_found`. */
  [[nodiscard]] reloco::result<std::size_t> try_decode(std::uint64_t address) const noexcept {
    for (std::size_t i = 0; i < map_count_; ++i)
      if (address >= maps_[i].base && address - maps_[i].base < maps_[i].size)
        return i;
    return reloco::unexpected(reloco::error::not_found);
  }

  /** @brief Executes @p t (reads fill `t.data`). Calls the fault hook on any non-`ok` result. */
  [[nodiscard]] bus_status access(txn &t) const noexcept {
    const bus_status st = route(t);
    if (st != bus_status::ok && fault_)
      (*fault_)(t, st);
    return st;
  }

  /** @brief As a `device` mapped on a parent bus: decodes @p t at @p offset, relative to its own window. */
  [[nodiscard]] bus_status access(std::uint64_t offset, txn &t) const noexcept {
    const std::uint64_t abs = t.address;
    t.address = offset;
    const bus_status st = access(t);
    t.address = abs;
    return st;
  }

  [[nodiscard]] bus_read_result read(std::uint64_t address, unsigned size,
                                     security_state state = security_state::secure,
                                     std::uint16_t master = 0) const noexcept {
    txn t;
    t.address = address;
    t.size = static_cast<std::uint8_t>(size & 0xffu);
    t.state = state;
    t.master = master;
    const bus_status st = access(t);
    return {st, st == bus_status::ok ? t.data : 0};
  }

  [[nodiscard]] bus_status write(std::uint64_t address, unsigned size, std::uint64_t value,
                                 security_state state = security_state::secure,
                                 std::uint16_t master = 0) const noexcept {
    txn t;
    t.address = address;
    t.size = static_cast<std::uint8_t>(size & 0xffu);
    t.write = true;
    t.data = value;
    t.state = state;
    t.master = master;
    return access(t);
  }

  /** @brief Resets every mapped device. */
  void reset() const noexcept {
    for (std::size_t i = 0; i < map_count_; ++i)
      maps_[i].dev.reset();
  }

private:
  struct RELOCO_POINTER mapping {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    device dev;
  };
  bus_status route(txn &t) const noexcept {
    if (!valid_access_size(t.size) || (t.address % t.size) != 0)
      return bus_status::bad_access;
    const auto idx = try_decode(t.address);
    if (!idx)
      return bus_status::decode_error;
    const mapping &m = maps_[*idx];
    const std::uint64_t offset = t.address - m.base;
    if (t.size > m.size - offset)
      return bus_status::decode_error; // straddles the end of the window
    for (std::size_t i = 0; i < filter_count_; ++i)
      if (!(*filters_[i])(t, *idx))
        return bus_status::denied;
    return m.dev.access(offset, t);
  }

  reloco::array<mapping, MaxMaps> maps_{};
  reloco::array<reloco::optional<bus_filter_fn>, (MaxFilters > 0 ? MaxFilters : 1)> filters_{};
  std::size_t map_count_ = 0;
  std::size_t filter_count_ = 0;
  reloco::optional<bus_fault_fn> fault_{};
};

/** @brief Exposes @p b as a `device` of @p window_size bytes, so it can be mapped on a parent bus. */
template <std::size_t M, std::size_t F>
[[nodiscard]] device make_device(const bus<M, F> &b RELOCO_LIFETIMEBOUND, std::uint64_t window_size,
                                 const char *RELOCO_STATIC_STR name = nullptr) noexcept {
  return device(b, window_size, name);
}

} // namespace structo::sim
