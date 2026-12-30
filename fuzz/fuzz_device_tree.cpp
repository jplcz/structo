// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Flattened device trees: read from front to back, indexed, and asked for what a kernel wants to know.
//
// Input: one byte (bit 0: the header is made right for what follows), then the blob.
// Checks beyond "no crash": reading ends, every node that begins ends, and the index has the reader's nodes.

#include "fuzz_common.hpp"

#include <structo/device_tree.hpp>
#include <structo/fdt_index.hpp>
#include <structo/fdt_initrd.hpp>
#include <structo/fdt_memory.hpp>
#include <structo/fdt_reader.hpp>

#include <reloco/endian.hpp>

#include <vector>

namespace {

using namespace structo::fdt;
using reloco::span;
using structo_fuzz::check;

void put(std::vector<std::byte> &blob, std::size_t at, std::size_t v) {
  reloco::try_store<reloco::byte_order::big>(span<std::byte>(blob).subspan(at), static_cast<std::uint32_t>(v)).value();
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  const std::uint8_t how = in.byte();
  const auto rest = in.rest();
  std::vector<std::byte> blob(rest.begin(), rest.end());
  if ((how & 1U) != 0 && blob.size() >= 40) { // else a changed size would be all that most inputs are about
    put(blob, 0, 0xD00DFEED);
    put(blob, 4, blob.size());
  }
  (void)fdt_reader::try_probe_size(blob);
  const auto reader = fdt_reader::try_create(blob);
  if (!reader)
    return;

  std::size_t reserved = 0;
  for (const auto &r : reader->mem_reserves()) {
    ++reserved;
    if (!r)
      break;
  }
  check(reserved <= blob.size() / 16 + 1, "the list of reservations is not longer than the blob");

  std::size_t events = 0, begun = 0, ended = 0;
  bool failed = false;
  fdt_reader all = *reader;
  for (const auto &e : all) {
    check(++events <= blob.size() / 4 + 2, "every event takes some of the blob");
    if (!e) {
      failed = true;
      break;
    }
    if (e->kind == fdt_event_kind::begin_node) {
      ++begun;
      structo_fuzz::touch(e->node_name);
    } else if (e->kind == fdt_event_kind::end_node) {
      ++ended;
    } else if (e->kind == fdt_event_kind::property) {
      structo_fuzz::touch(e->prop.name);
      structo_fuzz::touch(e->prop.value);
      (void)e->prop.try_as_u32();
      (void)e->prop.try_as_u64();
      if (const auto s = e->prop.try_as_string())
        structo_fuzz::touch(*s);
    }
  }
  check(failed || begun == ended, "a tree that is read to its end is balanced");

  static structo::device_tree_storage<256> storage;
  const auto tree = structo::device_tree::try_open(blob, storage);
  if (!tree)
    return;
  const auto &index = tree->index;
  check(index.node_count() <= begun, "the index has no more nodes than the tree");
  for (std::size_t i = 0; i < index.node_count(); ++i) {
    structo_fuzz::touch(index.name_of(i));
    if (const auto parent = index.try_parent_of(i); parent && *parent != fdt_index_npos)
      check(*parent < i, "a parent comes before its children");
    for (const auto &p : index.properties(i))
      if (!p)
        break;
    std::size_t children = 0;
    for (const std::size_t c : index.children(i)) {
      check(c < index.node_count() && ++children <= index.node_count(), "children are nodes, each once");
    }
  }
  for (const char *path : {"/", "/chosen", "/cpus/cpu@0", "/memory", "/soc/serial@10000000"})
    (void)index.find_by_path(path);
  (void)tree->try_bootargs();
  (void)tree->try_stdout_path();
  if (const auto initrd = find_initrd(index); initrd && *initrd)
    check((*initrd)->size_bytes() != 0, "an initrd has some bytes");
  structo::region_set<16> full, free;
  (void)try_extract_memory(*reader, full, free);
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
