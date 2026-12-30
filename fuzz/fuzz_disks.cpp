// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// What says how a disk is divided: MBR and GPT partition tables, the metadata of Linux software RAID, and the
// superblock of dm-verity.
//
// Input: one byte that picks the format (and whether checksums are made right, without which nothing behind them would
// be reached), then the first blocks of the disk.
// Checks beyond "no crash": a partition that is opened lies on the disk; iterating ends.

#include "fuzz_common.hpp"

#include <structo/detail/boot_bytes.hpp>
#include <structo/hw/partition_table.hpp>
#include <structo/hw/raid_disk.hpp>
#include <structo/hw/raid_md.hpp>
#include <structo/hw/ram_disk.hpp>
#include <structo/hw/verity_disk.hpp>

#include <reloco/endian.hpp>

#include <vector>

namespace {

using namespace structo::hw;
using reloco::span;
using structo_fuzz::check;
using bytes = std::vector<std::byte>;
namespace boot_bytes = structo::boot::detail;

constexpr std::size_t disk_size = std::size_t{128} << 10U;

std::uint32_t load32(const bytes &b, std::size_t at) {
  return reloco::try_load<std::uint32_t, reloco::byte_order::little>(span<const std::byte>(b).subspan(at)).value();
}
void store32(bytes &b, std::size_t at, std::uint32_t v) {
  reloco::try_store<reloco::byte_order::little>(span<std::byte>(b).subspan(at), v).value();
}

/** Makes the checksums of the GPT header in block 1 right. */
void seal_gpt(bytes &disk) {
  const std::uint64_t entries = std::uint64_t{load32(disk, 512 + 72)} * 512;
  const std::uint64_t size = std::uint64_t{load32(disk, 512 + 80)} * load32(disk, 512 + 84);
  if (entries < disk.size() && size <= disk.size() - entries)
    store32(disk, 512 + 88,
            boot_bytes::crc32_update(0, span<const std::byte>(disk).subspan(static_cast<std::size_t>(entries),
                                                                            static_cast<std::size_t>(size))));
  const std::uint32_t header = load32(disk, 512 + 12);
  if (header < 92 || header > 512)
    return;
  store32(disk, 512 + 16, 0);
  store32(disk, 512 + 16, boot_bytes::crc32_update(0, span<const std::byte>(disk).subspan(512, header)));
}

void read_partitions(block_device_ref dev) {
  const auto t = partition_table::try_open(dev);
  if (!t)
    return;
  (void)t->scheme();
  (void)t->used_backup_header();
  bytes block(dev.block_size());
  std::size_t seen = 0;
  auto all = t->entries();
  for (const auto &p : all) {
    check(++seen <= 70'000, "a partition table ends");
    if (!p)
      break;
    structo_fuzz::touch(p->name_view());
    if (seen > 256)
      continue;
    (void)t->try_get(p->number);
    auto part = t->try_open_partition(*p);
    if (!part)
      continue;
    check(part->first_lba() <= dev.block_count() && part->block_count() <= dev.block_count() - part->first_lba(),
          "a partition lies on its disk");
    const block_device_ref ref = part->as_block_device();
    if (ref.block_count() != 0)
      check(ref.try_read_blocks(ref.block_count() - 1, block).has_value(), "its last block can be read");
  }
  (void)t->find_by_type_guid(gpt_types::efi_system);
  (void)t->find_by_name("root");
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  const std::uint8_t pick = in.byte();
  bytes disk(disk_size);
  span<std::byte>(disk).first(in.size() < disk.size() ? in.size() : disk.size()).copy_from(in.take(disk.size()));

  switch (pick & 3U) {
  case 0:
  case 1: {
    if ((pick & 1U) != 0)
      seal_gpt(disk);
    read_only_ram_disk ram(disk, (pick & 4U) != 0 ? 4096 : 512);
    read_partitions(block_device_ref(ram));
    break;
  }
  case 2: {
    // Two or three disks with the same metadata but for their numbers; that of version 1.2 begins at 4 KiB.
    bytes second = disk, third = disk;
    bytes memory(std::size_t{64} << 10U);
    for (bytes *d : {&disk, &second, &third}) {
      const auto page = span<std::byte>(*d).subspan(4096, structo::hw::detail::md_room);
      const structo::hw::detail::md_page meta(page);
      if (d != &disk)
        meta.set<std::uint32_t>(160, meta.get<std::uint32_t>(160) + (d == &second ? 1U : 2U));
      if ((pick & 4U) != 0)
        meta.set(216, meta.checksum());
    }
    ram_disk a(disk), b(second), c(third);
    const reloco::array<block_device_ref, 3> disks{block_device_ref(a), block_device_ref(b), block_device_ref(c)};
    for (const block_device_ref &d : disks)
      (void)try_read_md(d, memory);
    reloco::array<raid_member, 8> members{};
    md_options options;
    options.force = (pick & 8U) != 0;
    if (auto array = try_open_md(disks.as_span().first((pick & 16U) != 0 ? 2 : 3), members, memory, options)) {
      const block_device_ref all = array->as_block_device();
      bytes block(all.block_size());
      check(all.block_count() <= 3 * (disk_size / 512), "an array is no larger than its disks");
      if (all.block_count() != 0) {
        (void)all.try_read_blocks(0, block);
        (void)all.try_read_blocks(all.block_count() - 1, block);
        (void)all.try_write_blocks(all.block_count() / 2, block);
      }
    }
    break;
  }
  default:
    if (const auto s = verity_superblock::try_parse(span<const std::byte>(disk).first(512))) {
      const auto shape = s->shape();
      structo_fuzz::touch(shape.salt);
      structo_fuzz::touch(s->algorithm());
      structo_fuzz::touch(s->uuid());
      (void)s->tree_begins(in.number(8));
      (void)shape.tree_size();
    }
    break;
  }
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
