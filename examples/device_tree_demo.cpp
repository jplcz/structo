// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Builds a structo::device_tree over a demo Flattened Device Tree blob and
// prints its /chosen bootargs and stdout-path -- the two properties almost
// every kernel/hypervisor boot path reads first.

#include <structo/device_tree.hpp>
#include <structo/fdt_writer.hpp>

#include <microfmt/microfmt.hpp>
#include <microfmt/sinks/stdio.hpp>
#include <reloco/array.hpp>
#include <reloco/c_file.hpp>
#include <reloco/lifetime.hpp>

using reloco::span;
using structo::fdt::fdt_writer;

namespace {

reloco::result<reloco::span<const std::byte>> build_demo_blob(reloco::span<std::byte> storage RELOCO_LIFETIMEBOUND) {
  auto made = fdt_writer::try_create(storage);
  if (!made)
    return reloco::unexpected(made.error());
  fdt_writer w = std::move(made).value();

  if (auto r = w.begin_node(""); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.begin_node("chosen"); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.property_string("bootargs", "console=ttyS0 root=/dev/vda1"); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.property_string("stdout-path", "serial0:115200n8"); !r)
    return reloco::unexpected(r.error());
  if (auto r = w.end_node(); !r) // end chosen
    return reloco::unexpected(r.error());
  if (auto r = w.end_node(); !r) // end /
    return reloco::unexpected(r.error());

  return std::move(w).finish();
}

} // namespace

int main() {
  reloco::array<std::byte, 1024> raw{};
  auto blob = build_demo_blob(span<std::byte>(raw.data(), raw.size()));
  if (!blob) {
    microfmt::println(reloco::c_file::err(), "failed to build demo DTB");
    return 1;
  }

  structo::device_tree_storage<8> storage;
  auto dt = structo::device_tree::try_open(*blob, storage);
  if (!dt) {
    microfmt::println(reloco::c_file::err(), "failed to open device tree");
    return 1;
  }

  auto bootargs = dt->try_bootargs();
  if (bootargs)
    microfmt::println("bootargs: {}", *bootargs);

  auto stdout_path = dt->try_stdout_path();
  if (stdout_path)
    microfmt::println("stdout-path: {}", *stdout_path);

  return 0;
}

