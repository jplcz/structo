// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file fdt_ranges.hpp
 * @brief `structo::pci::parse_fdt_ranges`: the host windows in a PCI node's `ranges` devicetree property (`compatible
 * = "pci-host-ecam-generic"` and every other PCI host binding).
 *
 * @code
 * reloco::array<structo::pci::host_window, 4> storage{};
 * reloco::external_vector<structo::pci::host_window> windows{reloco::span(storage)};
 * RELOCO_RETURN_IF_ERROR(structo::pci::parse_fdt_ranges(ranges_value, 2, windows)); // the root's #address-cells
 * @endcode
 */

#include "enumerate.hpp"

#include <reloco/error.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::pci {

/**
 * @brief Appends the windows of the `ranges` property @p value to @p out. @p parent_address_cells is `#address-cells`
 * of the node above the PCI node (1 or 2). Configuration-space entries are skipped.
 */
[[nodiscard]] inline reloco::result<void> parse_fdt_ranges(reloco::span<const std::byte> value,
                                                           unsigned parent_address_cells,
                                                           reloco::external_vector<host_window> &out) noexcept {
  if (parent_address_cells != 1 && parent_address_cells != 2)
    return reloco::unexpected(reloco::error::invalid_argument);
  const std::size_t cells = std::size_t{3} + parent_address_cells + 2; // PCI address, CPU address, size.
  if (value.size() % (cells * 4) != 0)
    return reloco::unexpected(reloco::error::invalid_argument);
  const auto cell = [value](std::size_t i) -> std::uint32_t {
    std::uint32_t v = 0;
    for (std::size_t b = 0; b < 4; ++b)
      v = (v << 8) | std::to_integer<std::uint32_t>(value[i * 4 + b]);
    return v;
  };
  const auto cell64 = [&cell](std::size_t i) { return (std::uint64_t{cell(i)} << 32) | cell(i + 1); };
  for (std::size_t at = 0; at < value.size() / 4; at += cells) {
    const std::uint32_t space = cell(at);
    host_window w;
    switch ((space >> 24) & 3) {
    case 1:
      w.kind = window_kind::io;
      break;
    case 2:
      w.kind = window_kind::memory32;
      break;
    case 3:
      w.kind = window_kind::memory64;
      break;
    default:
      continue;
    }
    w.bus_address = cell64(at + 1);
    w.cpu_address = parent_address_cells == 2 ? cell64(at + 3) : cell(at + 3);
    w.size = cell64(at + 3 + parent_address_cells);
    RELOCO_RETURN_IF_ERROR(out.try_push_back(w));
  }
  return {};
}

} // namespace structo::pci
