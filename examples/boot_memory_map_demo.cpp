// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Decodes a Flattened Device Tree blob's physical memory description into a
// structo::boot_memory_map, then prints every free region and the single
// largest one -- the two queries an early-boot page allocator bootstraps
// from before any heap exists.

#include <structo/boot_memory_map.hpp>
#include <structo/fdt_writer.hpp>

#include <microfmt/microfmt.hpp>
#include <microfmt/sinks/stdio.hpp>
#include <reloco/array.hpp>
#include <reloco/c_file.hpp>
#include <reloco/lifetime.hpp>

using reloco::span;
using structo::fdt::fdt_writer;

namespace {

// A single 1 GiB RAM range at 0x40000000 with a 4 KiB reserved carveout at
// its base, standing in for firmware/bootloader-supplied DTB bytes.
reloco::result<reloco::span<const std::byte>> build_demo_blob(reloco::span<std::byte> storage RELOCO_LIFETIMEBOUND) {
  auto made = fdt_writer::try_create(storage);
  if (!made)
    return reloco::unexpected(made.error());
  fdt_writer w = std::move(made).value();

  if (auto r = w.begin_node(""); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.property_u32("#address-cells", 2); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.property_u32("#size-cells", 1); !r)
    return reloco::unexpected(r.error());

  if (auto r = w.begin_node("memory@40000000"); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.property_string("device_type", "memory"); !r)
    return reloco::unexpected(r.error());
  const reloco::array<uint32_t, 3> reg{0x0, 0x40000000, 0x40000000};
  if (auto r = w.property_u32_array("reg", reg.as_span()); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.end_node(); !r)
    return reloco::unexpected(r.error());

  if (auto r = w.begin_node("reserved-memory"); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.property_u32("#address-cells", 2); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.property_u32("#size-cells", 1); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.begin_node("carveout@40000000"); !r)
    return reloco::unexpected(r.error());
  const reloco::array<uint32_t, 3> carveout_reg{0x0, 0x40000000, 0x1000};
  if (auto r = w.property_u32_array("reg", carveout_reg.as_span()); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.end_node(); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.end_node(); !r) // end /reserved-memory
    return reloco::unexpected(r.error());

  if (auto r = w.end_node(); !r) // end /
    return reloco::unexpected(r.error());

  return std::move(w).finish();
}

} // namespace

int main() {
  reloco::array<std::byte, 1024> storage{};
  auto blob = build_demo_blob(storage.as_span());
  if (!blob) {
    microfmt::println(reloco::c_file::err(), "failed to build demo DTB");
    return 1;
  }

  auto map = structo::boot_memory_map<8>::try_from_dtb(*blob);
  if (!map) {
    microfmt::println(reloco::c_file::err(), "failed to extract memory map");
    return 1;
  }

  microfmt::println("free regions:");
  for (std::size_t i = 0; i < map->free.size(); ++i)
    microfmt::println("  [{}] base={:#x} size={:#x}", i, map->free[i].base, map->free[i].size);

  auto largest = map->try_largest_free_region();
  if (largest) {
    microfmt::println("largest free region: base={:#x} size={:#x}", largest->base, largest->size);
  }

  return 0;
}
