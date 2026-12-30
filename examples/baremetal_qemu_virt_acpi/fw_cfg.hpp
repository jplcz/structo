// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file fw_cfg.hpp
 * @brief QEMU's virt boards have ACPI tables without a firmware that puts them into memory: they are files of the
 * `fw_cfg` device, with a list of what to do with them. `load_tables` does that, as UEFI firmware for QEMU would.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace fw_cfg {

/** The device: 8 bits of data, and the number of a file, big-endian. */
class device {
public:
  explicit device(std::uintptr_t base) noexcept : base_(base) {}
  void select(std::uint16_t file) const noexcept {
    *reinterpret_cast<volatile std::uint16_t *>(base_ + 8) = static_cast<std::uint16_t>(file << 8 | file >> 8);
  }
  void read(reloco::span<std::byte> out) const noexcept {
    for (std::byte &b : out)
      b = std::byte{*reinterpret_cast<volatile std::uint8_t *>(base_)};
  }
  std::uint32_t read_be(std::size_t n) const noexcept {
    std::uint32_t v = 0;
    while (n-- > 0)
      v = v << 8 | *reinterpret_cast<volatile std::uint8_t *>(base_);
    return v;
  }

private:
  std::uintptr_t base_;
};

using name = reloco::array<std::byte, 56>;
inline reloco::string_view text(reloco::span<const std::byte> n) noexcept {
  std::size_t size = 0;
  while (size < n.size() && n[size] != std::byte{0})
    ++size;
  return reloco::string_view::from_bytes(n.first(size));
}
/** Selects a file; returns its size, or 0. */
inline std::size_t open(const device &d, reloco::string_view wanted) noexcept {
  d.select(0x19); // the directory
  for (std::uint32_t left = d.read_be(4); left > 0; --left) {
    const std::uint32_t size = d.read_be(4);
    const auto number = static_cast<std::uint16_t>(d.read_be(2));
    (void)d.read_be(2);
    name n{};
    d.read(n);
    if (text(n) == wanted) {
      d.select(number);
      return size;
    }
  }
  return 0;
}

/** Puts the tables into @p memory. Returns the address of the RSDP. */
inline reloco::result<std::uint64_t> load_tables(const device &d, reloco::span<std::byte> memory) noexcept {
  struct file {
    name called{};
    reloco::span<std::byte> data{};
  };
  static reloco::array<file, 8> files{};
  static reloco::array<std::byte, 8192> script{};
  std::size_t count = 0;
  const std::size_t script_size = open(d, "etc/table-loader");
  if (script_size == 0 || script_size > script.size())
    return reloco::unexpected(reloco::error::not_found);
  d.read(script.as_span().first(script_size));

  const auto find = [&](reloco::span<const std::byte> n) noexcept -> reloco::span<std::byte> {
    for (std::size_t i = 0; i < count; ++i)
      if (text(files[i].called) == text(n))
        return files[i].data;
    return {};
  };
  const auto u32 = [](reloco::span<const std::byte> b) noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = 4; i-- > 0;)
      v = v << 8 | std::to_integer<std::uint32_t>(b[i]);
    return v;
  };
  for (std::size_t at = 0; at + 128 <= script_size; at += 128) {
    const reloco::span<const std::byte> command = script.as_span().subspan(at, 128), first = command.subspan(4, 56);
    switch (u32(command)) {
    case 1: { // allocate
      const std::size_t size = open(d, text(first)), align = u32(command.subspan(60, 4));
      const std::size_t skip = (align - reinterpret_cast<std::uintptr_t>(memory.data()) % align) % align;
      if (size == 0 || count == files.size() || memory.size() < skip + size)
        return reloco::unexpected(reloco::error::no_space);
      files[count].called.as_span().copy_from(first);
      files[count].data = memory.subspan(skip, size);
      d.read(files[count++].data);
      memory = memory.subspan(skip + size);
      break;
    }
    case 2: { // add the address of the second file to a number in the first
      const auto to = find(first), of = find(command.subspan(60, 56));
      const std::size_t offset = u32(command.subspan(116, 4)), size = std::to_integer<std::size_t>(command[120]);
      if (to.size() < offset + size || of.empty())
        return reloco::unexpected(reloco::error::out_of_bounds);
      std::uint64_t carry = reinterpret_cast<std::uintptr_t>(of.data());
      for (std::size_t i = 0; i < size; ++i) {
        carry += std::to_integer<std::uint64_t>(to[offset + i]);
        to[offset + i] = static_cast<std::byte>(carry & 0xFF);
        carry >>= 8;
      }
      break;
    }
    case 3: { // checksum
      const auto to = find(first);
      const std::size_t offset = u32(command.subspan(60, 4)), start = u32(command.subspan(64, 4)),
                        size = u32(command.subspan(68, 4));
      if (to.size() < start + size || offset >= to.size())
        return reloco::unexpected(reloco::error::out_of_bounds);
      unsigned sum = 0;
      for (const std::byte b : to.subspan(start, size))
        sum += std::to_integer<unsigned>(b);
      to[offset] = static_cast<std::byte>((std::to_integer<unsigned>(to[offset]) - sum) & 0xFF);
      break;
    }
    default:
      break; // It wants to know an address: only for virtual machines that are moved.
    }
  }
  for (std::size_t i = 0; i < count; ++i)
    if (text(files[i].called) == "etc/acpi/rsdp")
      return reinterpret_cast<std::uintptr_t>(files[i].data.data());
  return reloco::unexpected(reloco::error::not_found);
}

} // namespace fw_cfg
