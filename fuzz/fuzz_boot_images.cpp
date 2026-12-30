// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// What a boot loader is given to start, and what it hands on: ELF files, U-Boot images and environments, Trusted
// Firmware's packages, Linux images of every architecture, and UEFI's tables.
//
// Input: one byte that picks the format (its upper bits are options), then the image.
// Checks beyond "no crash": a segment's bytes lie in the file; loading and relocating stay within the memory they are
// given; iterating ends.

#include "fuzz_common.hpp"

#include <structo/boot/arm_tf_fip.hpp>
#include <structo/boot/decompress.hpp>
#include <structo/boot/elf_loader.hpp>
#include <structo/boot/linux_arm.hpp>
#include <structo/boot/linux_image_header.hpp>
#include <structo/boot/linux_x86.hpp>
#include <structo/boot/uboot.hpp>
#include <structo/boot/uefi.hpp>
#include <structo/detail/boot_bytes.hpp>

#include <reloco/endian.hpp>

#include <vector>

namespace {

using namespace structo::boot;
using reloco::span;
using structo_fuzz::check;
using bytes = std::vector<std::byte>;

template <typename Reader> void drain(Reader &&r, std::size_t limit) {
  std::size_t n = 0;
  for (const auto &e : r) {
    check(++n <= limit, "a list is not longer than its bytes");
    if (!e)
      break;
  }
}

void read_elf(span<const std::byte> file, std::uint8_t options) {
  elf::load_policy policy;
  policy.allow_writable_executable = (options & 1U) != 0;
  policy.allow_entry_outside_text = (options & 2U) != 0;
  policy.allow_interpreter = (options & 4U) != 0;
  policy.max_memory_size = std::uint64_t{1} << 20U;
  const auto image = elf::elf_image::try_parse(file, policy);
  if (!image)
    return;
  check(image->memory_size() <= policy.max_memory_size, "the policy limits the memory");
  for (std::size_t i = 0; i < image->segment_count(); ++i) {
    const auto s = image->program_header(i);
    if (!s)
      continue;
    if (const auto b = image->segment_bytes(*s)) {
      check(b->size() == s->file_size, "a segment has as many bytes as it says");
      structo_fuzz::touch(*b);
    }
  }
  bytes memory(static_cast<std::size_t>(image->memory_size()));
  if (image->try_load_contiguous(memory))
    (void)image->try_relocate(memory, 0x4000'0000);
}

void read_uboot(span<const std::byte> blob, std::uint8_t options) {
  namespace le = structo::boot::detail;
  bytes b(blob.begin(), blob.end());
  if ((options & 1U) != 0) { // an environment
    const bool redundant = (options & 2U) != 0;
    const std::size_t head = redundant ? 5 : 4;
    if (b.size() < head)
      return;
    reloco::try_store<reloco::byte_order::little>(span<std::byte>(b),
                                                  le::crc32_update(0, span<const std::byte>(b).subspan(head)))
        .value();
    if (const auto env = uboot::env_reader::try_create(b, redundant)) {
      for (const char *key : {"bootcmd", "bootargs", "", "x"})
        if (const auto v = env->find(key))
          structo_fuzz::touch(*v);
    }
    return;
  }
  (void)uboot::detect_format(b);
  if (b.size() < uboot::image_header_size)
    return;
  // The checksums that everything else depends on.
  const span<std::byte> all(b);
  reloco::try_store<reloco::byte_order::big>(all, uboot::image_magic).value();
  reloco::try_store<reloco::byte_order::big>(
      all.subspan(24), le::crc32_update(0, span<const std::byte>(b).subspan(uboot::image_header_size)))
      .value();
  if (const auto crc = uboot::try_compute_header_crc(b))
    reloco::try_store<reloco::byte_order::big>(all.subspan(4), *crc).value();
  if (const auto image = uboot::try_parse_image(b))
    structo_fuzz::touch(image->payload);
}

void read_linux(span<const std::byte> image) {
  (void)linux_arm64::try_parse_image_header(image);
  (void)linux_riscv::try_parse_image_header(image);
  (void)linux_arm::try_parse_zimage_header(image);
  if (const auto list = linux_arm::atag_reader::try_create(image)) {
    std::size_t n = 0;
    linux_arm::atag_reader tags = *list;
    for (const auto &t : tags) {
      check(++n <= image.size() / 8 + 1, "every tag takes some of the list");
      if (!t)
        break;
      (void)linux_arm::try_decode_mem(*t);
      (void)linux_arm::try_decode_initrd2(*t);
      if (const auto line = linux_arm::try_decode_cmdline(*t))
        structo_fuzz::touch(*line);
    }
  }
}

void read_x86(span<const std::byte> page) {
  bytes b(4096);
  const std::size_t n = page.size() < b.size() ? page.size() : b.size();
  span<std::byte>(b).first(n).copy_from(page.first(n));
  (void)linux_x86::try_parse_setup_header(b);
  const auto params = linux_x86::boot_params_reader::try_create(b);
  if (!params)
    return;
  (void)params->try_header();
  for (std::size_t i = 0; i < 260; ++i)
    (void)params->try_e820(i);
  (void)params->try_cmdline_address();
  (void)params->try_ramdisk();
  (void)params->try_efi_info();
  (void)params->try_screen_info();
  (void)params->try_setup_data_address();
}

void read_uefi(span<const std::byte> table, std::uint8_t options) {
  const std::size_t stride = 40 + 8 * std::size_t{options & 3U};
  if (auto map = uefi::memory_map_reader::try_create(table.first(table.size() / stride * stride), stride)) {
    const std::size_t count = map->count();
    drain(*map, count);
  }
  (void)uefi::memory_map_reader::try_create(table, options);
  const unsigned bits = (options & 1U) != 0 ? 64 : 32;
  const std::size_t entry = bits == 64 ? 24 : 20;
  if (auto config = uefi::config_table_reader::try_create(table.first(table.size() / entry * entry), bits))
    drain(*config, table.size());
  (void)uefi::try_decode_system_table64(table);
  (void)uefi::try_decode_gop_mode_info(table);
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  const std::uint8_t pick = in.byte();
  const auto options = static_cast<std::uint8_t>(pick >> 3U);
  const auto image = in.rest();
  switch (pick & 7U) {
  case 0:
  case 1:
    read_elf(image, options);
    break;
  case 2:
    read_uboot(image, options);
    break;
  case 3:
    if (const auto fip = arm_tf_fip::fip_reader::try_create(image)) {
      std::size_t n = 0;
      for (const auto &e : fip->entries()) {
        check(++n <= image.size() / arm_tf_fip::toc_entry_size + 1, "every entry takes some of the package");
        if (!e)
          break;
        structo_fuzz::touch(e->payload);
      }
    }
    break;
  case 4:
    read_linux(image);
    break;
  case 5:
    read_x86(image);
    break;
  case 6:
    read_uefi(image, options);
    break;
  default: {
    bytes out(std::size_t{64} << 10U);
    static payload_workspace work;
    if (const auto r = decompress_payload(image, out, work))
      check(r->produced <= out.size(), "what was unpacked fits");
    break;
  }
  }
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
