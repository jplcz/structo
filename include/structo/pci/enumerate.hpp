// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file enumerate.hpp
 * @brief Finding PCI functions and giving them bus numbers and addresses.
 *
 * - `scan()` walks every bus behind a host bridge, numbers the buses behind PCI-to-PCI bridges (or keeps the
 *   firmware's numbers), and records each function with the sizes of its BARs.
 * - `assign_resources()` places every BAR and bridge window inside the host bridge's windows and programs them.
 *
 * Neither allocates or recurses: the caller supplies one `device` record per function. The records come in the
 * order of the walk, so everything behind a bridge directly follows it.
 *
 * @code
 * reloco::array<structo::pci::device, 32> storage{};
 * reloco::external_vector<structo::pci::device> devices{reloco::span(storage)};
 * RELOCO_RETURN_IF_ERROR(structo::pci::scan(config, {}, devices));
 * RELOCO_RETURN_IF_ERROR(structo::pci::assign_resources(config, windows, devices));
 * for (const auto &d : reloco::span(storage).first(devices.size()))
 *   if (d.class_code == structo::pci::class_code::nvme)
 *     start_nvme(d.bars[0].cpu_address, d.bars[0].decoded.size);
 * @endcode
 *
 * ### Limits
 *
 * No SR-IOV virtual functions, no ARI (device numbers other than 0 behind a PCI Express port), no hot plug: a
 * bridge with nothing behind it gets one bus and no windows. Expansion ROMs stay off.
 */

#include "config_space.hpp"
#include "function.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::pci {

/** @brief The three address ranges PCI devices and bridges decode. */
enum class window_kind : std::uint8_t {
  io,
  memory32, ///< Below 4 GiB on the bus.
  memory64, ///< Prefetchable memory anywhere.
};

/** @brief A range of bus addresses a host bridge forwards, and where the CPU sees it. */
struct host_window {
  window_kind kind = window_kind::memory32;
  std::uint64_t bus_address = 0;
  std::uint64_t cpu_address = 0;
  std::uint64_t size = 0;
};

/** @brief A BAR and the address the CPU reaches it at. */
struct device_bar {
  bar decoded{};
  std::uint64_t cpu_address = 0; ///< Set by `assign_resources()`; 0 while unassigned.
};

/** @brief A function found by `scan()`. */
struct device {
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  address where{};
  std::uint16_t vendor_id = 0;
  std::uint16_t device_id = 0;
  std::uint32_t class_code = 0; ///< 24 bits, see `pci::class_code`.
  bool is_bridge = false;       ///< A PCI-to-PCI bridge (header type 1).
  std::uint8_t secondary_bus = 0;
  std::uint8_t subordinate_bus = 0;
  bool bridge_io = false;         ///< The bridge has an I/O window.
  bool bridge_prefetch64 = false; ///< The bridge has a 64-bit prefetchable window.
  std::size_t parent = npos;      ///< Index of the bridge it is behind, or `npos` on the first bus.
  reloco::array<device_bar, 6> bars{};
  /// Bridges: the windows below them, one per `window_kind`; `assign_resources()` fills them in.
  reloco::array<host_window, 3> windows{};

  [[nodiscard]] constexpr bool matches(std::uint32_t code) const noexcept {
    // Class codes above 0xFFFF include the programming interface.
    return code > 0xFFFF ? class_code == code : (class_code >> 8) == code;
  }
};

struct scan_options {
  std::uint8_t first_bus = 0;
  std::uint8_t last_bus = 255;
  /// Number the buses behind bridges; false keeps the numbers firmware gave them.
  bool assign_buses = true;
};

namespace detail {

/** @brief Records the function at @p fn in @p d: identity and BAR sizes. Leaves it not decoding if @p stop. */
[[nodiscard]] inline reloco::result<void> describe(const function &fn, std::uint8_t header, bool stop,
                                                   device &d) noexcept {
  d.where = fn.where();
  RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id, fn.id());
  d.vendor_id = static_cast<std::uint16_t>(id);
  d.device_id = static_cast<std::uint16_t>(id >> 16);
  RELOCO_ASSIGN_OR_RETURN(d.class_code, fn.class_code());
  d.is_bridge = (header & 0x7F) == 1;
  // A host bridge's own BARs may map system memory; leave them alone.
  if (d.matches(class_code::host_bridge) || (header & 0x7F) > 1)
    return {};
  RELOCO_ASSIGN_OR_RETURN(const std::uint16_t old, fn.read<std::uint16_t>(reg::command));
  constexpr std::uint16_t decode = command::io_space | command::memory_space;
  RELOCO_RETURN_IF_ERROR(fn.set_command(0, decode));
  const unsigned count = d.is_bridge ? 2 : 6;
  for (unsigned i = 0; i < count; ++i) {
    RELOCO_ASSIGN_OR_RETURN(d.bars[i].decoded, fn.size_bar(i));
    if (d.bars[i].decoded.kind == bar_kind::memory64)
      ++i;
  }
  if (!stop)
    RELOCO_RETURN_IF_ERROR(fn.write(reg::command, old));
  if (!d.is_bridge)
    return {};
  // An unimplemented window's registers are read-only zero.
  RELOCO_ASSIGN_OR_RETURN(const std::uint16_t io, fn.read<std::uint16_t>(reg::io_base));
  if (io == 0 && stop) {
    RELOCO_RETURN_IF_ERROR(fn.write<std::uint16_t>(reg::io_base, 0x00F0));
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t probe, fn.read<std::uint16_t>(reg::io_base));
    d.bridge_io = probe != 0;
    RELOCO_RETURN_IF_ERROR(fn.write<std::uint16_t>(reg::io_base, 0));
  } else {
    d.bridge_io = io != 0;
  }
  RELOCO_ASSIGN_OR_RETURN(const std::uint16_t prefetch, fn.read<std::uint16_t>(reg::prefetch_base));
  d.bridge_prefetch64 = (prefetch & 0xF) == 1;
  return {};
}

/** @brief Whether only device 0 can be behind @p bridge: it is a PCI Express root or downstream port. */
[[nodiscard]] inline reloco::result<bool> is_port(const function &bridge) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const auto cap, bridge.find_capability(capability::pci_express));
  if (!cap)
    return false;
  RELOCO_ASSIGN_OR_RETURN(const std::uint16_t flags, bridge.read<std::uint16_t>(*cap + 2u));
  const unsigned type = (flags >> 4) & 0xF;
  return type == 4 || type == 6;
}

/** @brief Sets a bridge's primary, secondary and subordinate bus, keeping its latency timer. */
[[nodiscard]] inline reloco::result<void> write_buses(const function &bridge, std::uint8_t primary,
                                                      std::uint8_t secondary, std::uint8_t subordinate) noexcept {
  RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, bridge.read<std::uint32_t>(reg::primary_bus));
  return bridge.write(reg::primary_bus, (old & 0xFF00'0000u) | (std::uint32_t{subordinate} << 16) |
                                            (std::uint32_t{secondary} << 8) | primary);
}

} // namespace detail

/**
 * @brief Finds every function behind a host bridge and appends a record of each to @p out.
 *
 * While a BAR is sized its function stops decoding for a moment. With `assign_buses` functions are left not
 * decoding at all, ready for `assign_resources()`; otherwise their command register is put back, so nothing (a
 * console, say) may use a device during the scan.
 *
 * Fails with `error::capacity_exceeded` when @p out is full, and `error::resource_exhausted` when the bus numbers
 * run out.
 */
[[nodiscard]] inline reloco::result<void> scan(config_ref config, const scan_options &opts,
                                               reloco::external_vector<device> &out) noexcept {
  std::size_t bridge = device::npos; // The bridge whose secondary bus is being walked.
  unsigned bus = opts.first_bus;
  unsigned next_bus = bus + 1u;
  unsigned devfn = 0;
  bool only_device0 = false;
  for (;;) {
    if (devfn >= (only_device0 ? 8u : 256u)) {
      // This bus is done: close its bridge and go on after it.
      if (bridge == device::npos)
        return {};
      device &b = out[bridge];
      if (opts.assign_buses) {
        b.subordinate_bus = static_cast<std::uint8_t>(next_bus - 1);
        RELOCO_RETURN_IF_ERROR(
            detail::write_buses(function(config, b.where), b.where.bus, b.secondary_bus, b.subordinate_bus));
      }
      bus = b.where.bus;
      devfn = (b.where.device * 8u) + b.where.function;
      bridge = b.parent;
      only_device0 = false;
      if (bridge != device::npos) {
        RELOCO_ASSIGN_OR_RETURN(only_device0, detail::is_port(function(config, out[bridge].where)));
      }
    } else {
      const auto here = address::from_requester_id(static_cast<std::uint16_t>((bus << 8) | devfn));
      const function fn(config, here);
      RELOCO_ASSIGN_OR_RETURN(const bool present, fn.present());
      if (present) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint8_t header, fn.read<std::uint8_t>(reg::header_type));
        // Filled in place: a record is too big for a kernel stack.
        RELOCO_RETURN_IF_ERROR(out.try_emplace_back());
        device &d = out.back();
        d.parent = bridge;
        RELOCO_RETURN_IF_ERROR(detail::describe(fn, header, opts.assign_buses, d));
        if (d.is_bridge) {
          if (opts.assign_buses) {
            if (next_bus > opts.last_bus)
              return reloco::unexpected(reloco::error::resource_exhausted);
            d.secondary_bus = static_cast<std::uint8_t>(next_bus++);
            d.subordinate_bus = opts.last_bus;
            RELOCO_RETURN_IF_ERROR(detail::write_buses(fn, here.bus, d.secondary_bus, d.subordinate_bus));
          } else {
            RELOCO_ASSIGN_OR_RETURN(const std::uint32_t buses, fn.read<std::uint32_t>(reg::primary_bus));
            d.secondary_bus = static_cast<std::uint8_t>(buses >> 8);
            d.subordinate_bus = static_cast<std::uint8_t>(buses >> 16);
          }
        }
        // Firmware's numbers are only followed downwards, so a loop in them cannot trap the walk.
        if (d.is_bridge && d.secondary_bus > bus && d.secondary_bus <= opts.last_bus) {
          bridge = out.size() - 1;
          RELOCO_ASSIGN_OR_RETURN(only_device0, detail::is_port(fn));
          bus = d.secondary_bus;
          devfn = 0;
          continue;
        }
      }
    }
    // On to the next function; functions 1-7 exist only if function 0 says so.
    if ((devfn & 7) == 0) {
      const auto here = address::from_requester_id(static_cast<std::uint16_t>((bus << 8) | devfn));
      RELOCO_ASSIGN_OR_RETURN(const bool present, function(config, here).present());
      bool multi = false;
      if (present) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint8_t header, function(config, here).read<std::uint8_t>(reg::header_type));
        multi = (header & 0x80) != 0;
      }
      devfn += multi ? 1 : 8;
    } else {
      ++devfn;
    }
  }
}

namespace detail {

/** @brief What a window needs: its size, a multiple of its alignment. */
struct need {
  std::uint64_t size = 0;
  std::uint64_t align = 0;
};

/** @brief Bridge windows come in 4 KiB steps of I/O and 1 MiB steps of memory. */
[[nodiscard]] constexpr std::uint64_t window_step(window_kind k) noexcept {
  return k == window_kind::io ? 0x1000 : 0x10'0000;
}

/** @brief Whether the functions behind record @p parent can use 64-bit prefetchable addresses. */
[[nodiscard]] inline bool reaches_memory64(const reloco::external_vector<device> &devices, std::size_t parent,
                                           bool host_has_it) noexcept {
  for (; parent != device::npos; parent = devices[parent].parent)
    if (!devices[parent].bridge_prefetch64)
      return false;
  return host_has_it;
}

[[nodiscard]] inline window_kind window_of(const bar &b, bool memory64) noexcept {
  if (b.kind == bar_kind::io)
    return window_kind::io;
  return b.kind == bar_kind::memory64 && b.prefetchable && memory64 ? window_kind::memory64 : window_kind::memory32;
}

[[nodiscard]] constexpr std::size_t index_of(window_kind k) noexcept { return static_cast<std::size_t>(k); }

/** @brief The end of the run of records behind record @p bridge (or of all of them, for `npos`). */
[[nodiscard]] inline std::size_t subtree_end(const reloco::external_vector<device> &devices,
                                             std::size_t bridge) noexcept {
  if (bridge == device::npos)
    return devices.size();
  std::size_t end = bridge + 1;
  // Records follow their bridge, so the run ends at the first one whose parent is before it.
  while (end < devices.size() && devices[end].parent != device::npos && devices[end].parent >= bridge)
    ++end;
  return end;
}

/** @brief Programs the window @p w (size 0 closes it) of a bridge. */
[[nodiscard]] inline reloco::result<void> write_window(const function &fn, const device &d,
                                                       const host_window &w) noexcept {
  const bool open = w.size != 0;
  const std::uint64_t first = open ? w.bus_address : 0xFFF0'0000;
  const std::uint64_t last = open ? w.bus_address + w.size - 1 : 0;
  switch (w.kind) {
  case window_kind::io: {
    if (!d.bridge_io)
      return {};
    const std::uint64_t io_first = open ? first : 0xF000;
    RELOCO_RETURN_IF_ERROR(
        fn.write(reg::io_base, static_cast<std::uint16_t>(((io_first >> 8) & 0xF0) | (last & 0xF000))));
    return fn.write(reg::io_base_upper, static_cast<std::uint32_t>(((open ? first : 0) >> 16) | ((last >> 16) << 16)));
  }
  case window_kind::memory32:
    return fn.write(reg::memory_base, static_cast<std::uint32_t>(((first >> 16) & 0xFFF0) | (last & 0xFFF0'0000)));
  case window_kind::memory64:
    RELOCO_RETURN_IF_ERROR(
        fn.write(reg::prefetch_base, static_cast<std::uint32_t>(((first >> 16) & 0xFFF0) | (last & 0xFFF0'0000))));
    if (!d.bridge_prefetch64)
      return {};
    RELOCO_RETURN_IF_ERROR(fn.write(reg::prefetch_base_upper, static_cast<std::uint32_t>(open ? first >> 32 : 0)));
    return fn.write(reg::prefetch_limit_upper, static_cast<std::uint32_t>(last >> 32));
  }
  return {};
}

} // namespace detail

/**
 * @brief Gives every BAR and bridge window of @p devices (one `scan()` with `assign_buses`) an address in the host's
 * @p windows, programs them, and turns decoding on.
 *
 * At most one window of each kind is used: the first with that kind. Without a `memory64` window all memory goes to
 * `memory32`. An I/O BAR that fits nowhere stays unassigned (`cpu_address` 0), as modern devices do without; memory
 * that does not fit fails with `error::resource_exhausted`, before anything is programmed.
 *
 * Bus mastering stays off, except in bridges: each driver turns it on for its device.
 */
[[nodiscard]] inline reloco::result<void> assign_resources(config_ref config, reloco::span<const host_window> windows,
                                                           reloco::external_vector<device> &devices) noexcept {
  reloco::array<host_window, 3> root{};
  for (std::size_t k = 0; k < 3; ++k)
    root[k].kind = static_cast<window_kind>(k);
  for (const host_window &w : windows)
    if (host_window &r = root[detail::index_of(w.kind)]; r.size == 0)
      r = w;
  for (host_window &r : root) {
    // Devices take a BAR of 0 for an unassigned one, so nothing is placed there.
    const std::uint64_t step = detail::window_step(r.kind);
    if (r.size != 0 && r.bus_address == 0) {
      const std::uint64_t cut = r.size < step ? r.size : step;
      r.bus_address += cut;
      r.cpu_address += cut;
      r.size -= cut;
    }
  }
  for (std::size_t i = 0; i < devices.size(); ++i)
    for (std::size_t k = 0; k < 3; ++k)
      devices[i].windows[k] = host_window{static_cast<window_kind>(k), 0, 0, 0};
  const bool host64 = root[detail::index_of(window_kind::memory64)].size != 0;

  // What each bridge needs, from the innermost outwards: a bridge's records follow it, so go backwards. The need is
  // kept in the bridge's window until its address is known (bus_address holds the alignment meanwhile). Every item's
  // size is a multiple of its alignment, so placing them by falling alignment leaves no holes: sizes simply add up.
  reloco::array<detail::need, 3> total{};
  for (std::size_t i = devices.size(); i-- > 0;) {
    const std::size_t parent = devices[i].parent;
    const bool memory64 = detail::reaches_memory64(devices, parent, host64);
    reloco::array<detail::need, 3> own{};
    auto add = [&own](window_kind k, std::uint64_t size, std::uint64_t align) {
      detail::need &n = own[detail::index_of(k)];
      n.size = reloco::saturating_sum(n.size, size);
      n.align = n.align < align ? align : n.align;
    };
    device &d = devices[i];
    for (const device_bar &b : d.bars)
      if (b.decoded)
        add(detail::window_of(b.decoded, memory64), b.decoded.size, b.decoded.size);
    if (d.is_bridge) {
      for (std::size_t k = 0; k < 3; ++k) {
        host_window &w = d.windows[k];
        if (w.size == 0)
          continue;
        const std::uint64_t step = detail::window_step(w.kind);
        w.bus_address = w.bus_address < step ? step : w.bus_address;
        w.size = reloco::saturating_next_multiple_of(w.size, w.bus_address);
        if (w.kind == window_kind::io && !d.bridge_io)
          w.size = 0; // The I/O BARs below stay unassigned.
        else
          add(w.kind, w.size, w.bus_address);
      }
    }
    for (std::size_t k = 0; k < 3; ++k) {
      if (parent == device::npos) {
        total[k].size = reloco::saturating_sum(total[k].size, own[k].size);
        total[k].align = total[k].align < own[k].align ? own[k].align : total[k].align;
      } else {
        host_window &w = devices[parent].windows[k];
        w.size = reloco::saturating_sum(w.size, own[k].size);
        w.bus_address = w.bus_address < own[k].align ? own[k].align : w.bus_address;
      }
    }
  }
  for (std::size_t k = 0; k < 3; ++k) {
    // The start of the host's window may not be aligned; what is skipped must fit too.
    const std::uint64_t mask = total[k].align == 0 ? 0 : total[k].align - 1;
    const std::uint64_t skip = (~root[k].bus_address + 1) & mask;
    if (static_cast<window_kind>(k) != window_kind::io && total[k].size != 0 &&
        (skip > root[k].size || total[k].size > root[k].size - skip))
      return reloco::unexpected(reloco::error::resource_exhausted);
  }

  // Place the items of the first bus, then of each bridge; a bridge comes before its records, so its own window is
  // known by then.
  for (std::size_t at = 0; at <= devices.size(); ++at) {
    const std::size_t container = at == 0 ? device::npos : at - 1;
    if (container != device::npos && !devices[container].is_bridge)
      continue;
    const std::size_t begin = container == device::npos ? 0 : container + 1;
    const std::size_t end = detail::subtree_end(devices, container);
    const bool memory64 = detail::reaches_memory64(devices, container, host64);
    for (std::size_t k = 0; k < 3; ++k) {
      const host_window from = container == device::npos ? root[k] : devices[container].windows[k];
      std::uint64_t used = 0;
      auto place = [&from, &used](std::uint64_t size, std::uint64_t align) -> std::uint64_t {
        const std::uint64_t skip = (~(from.bus_address + used) + 1) & (align - 1);
        if (from.size == 0 || skip > from.size - used || size > from.size - used - skip)
          return ~std::uint64_t{0};
        const std::uint64_t offset = used + skip;
        used = offset + size;
        return offset;
      };
      for (unsigned shift = 64; shift-- > 2;) {
        const std::uint64_t align = std::uint64_t{1} << shift;
        for (std::size_t i = begin; i < end; ++i) {
          device &d = devices[i];
          if (d.parent != container)
            continue;
          for (device_bar &b : d.bars) {
            if (b.decoded.size != align || detail::index_of(detail::window_of(b.decoded, memory64)) != k)
              continue;
            const std::uint64_t offset = place(b.decoded.size, align);
            b.decoded.address = offset == ~std::uint64_t{0} ? 0 : from.bus_address + offset;
            b.cpu_address = offset == ~std::uint64_t{0} ? 0 : from.cpu_address + offset;
          }
          host_window &w = d.windows[k];
          if (d.is_bridge && w.size != 0 && w.bus_address == align) {
            const std::uint64_t offset = place(w.size, align);
            w.bus_address = offset == ~std::uint64_t{0} ? 0 : from.bus_address + offset;
            w.cpu_address = offset == ~std::uint64_t{0} ? 0 : from.cpu_address + offset;
            w.size = offset == ~std::uint64_t{0} ? 0 : w.size;
          }
        }
      }
    }
  }

  for (std::size_t i = 0; i < devices.size(); ++i) {
    const device &d = devices[i];
    if (d.matches(class_code::host_bridge))
      continue;
    const function fn(config, d.where);
    std::uint16_t decode = 0;
    for (unsigned b = 0; b < 6; ++b) {
      if (!d.bars[b].decoded || d.bars[b].decoded.address == 0)
        continue;
      RELOCO_RETURN_IF_ERROR(fn.write_bar(b, d.bars[b].decoded, d.bars[b].decoded.address));
      decode |= d.bars[b].decoded.kind == bar_kind::io ? command::io_space : command::memory_space;
    }
    if (d.is_bridge) {
      for (const host_window &w : d.windows)
        RELOCO_RETURN_IF_ERROR(detail::write_window(fn, d, w));
      decode = command::io_space | command::memory_space | command::bus_master;
    }
    RELOCO_RETURN_IF_ERROR(fn.set_command(decode));
  }
  return {};
}

/** @brief Finds the CPU addresses of BARs firmware already programmed (a `scan()` without `assign_buses`). */
inline void locate_resources(reloco::span<const host_window> windows,
                             reloco::external_vector<device> &devices) noexcept {
  for (std::size_t i = 0; i < devices.size(); ++i)
    for (device_bar &b : devices[i].bars)
      for (const host_window &w : windows)
        if (b.decoded && b.decoded.address != 0 && (w.kind == window_kind::io) == (b.decoded.kind == bar_kind::io) &&
            b.decoded.address >= w.bus_address && b.decoded.size <= w.size &&
            b.decoded.address - w.bus_address <= w.size - b.decoded.size)
          b.cpu_address = w.cpu_address + (b.decoded.address - w.bus_address);
}

/**
 * @brief The INTx pin (1-4) a function's pin becomes on the bus above a bridge: the standard swizzle. Apply once
 * per bridge up to the first bus, then look the pin up in the host's `interrupt-map` or `_PRT`.
 */
[[nodiscard]] constexpr std::uint8_t swizzle_intx(std::uint8_t pin, std::uint8_t device) noexcept {
  return static_cast<std::uint8_t>(((pin - 1u + device) % 4) + 1);
}

} // namespace structo::pci
