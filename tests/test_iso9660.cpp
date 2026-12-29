// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// fs/iso9660.hpp: images made by the usual tools.

#include "iso9660_images.hpp"

#include <structo/fs/filesystem_ref.hpp>
#include <structo/fs/iso9660.hpp>
#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/ram_disk.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/xz.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {

using namespace structo::fs;
using reloco::error;
using reloco::span;
using reloco::string_view;
using bytes = std::vector<std::byte>;

/** @brief One of the images, all of which are whole blocks of 2048 bytes. */
bytes image(string_view name) {
  bytes packed;
  for (const unsigned char c : test_images::iso_images_xz) {
    packed.push_back(static_cast<std::byte>(c));
  }
  bytes all(test_images::iso_images_size);
  reloco::lzma_workspace work;
  const auto r = reloco::xz_decompress(packed, all, work);
  EXPECT_TRUE(r && r->produced == all.size());
  std::size_t at = 0;
  bytes out;
  for (const auto &i : test_images::iso_images) {
    if (i.name == name) {
      for (const std::byte b : span<const std::byte>(all).subspan(at, i.size)) {
        out.push_back(b);
      }
    }
    at += i.size;
  }
  EXPECT_FALSE(out.empty());
  EXPECT_EQ(out.size() % 2048, 0U);
  return out;
}
std::string text(string_view v) {
  std::string s;
  for (const char c : v) {
    s.push_back(c);
  }
  return s;
}
bytes kernel(std::size_t from, std::size_t size) {
  bytes b;
  for (std::size_t i = from; i < from + size; ++i) {
    b.push_back(static_cast<std::byte>((i * 7 + i / 251) & 255U));
  }
  return b;
}
/** @brief All of a file, read in pieces of @p piece. */
bytes contents(const filesystem_ref &fs, string_view path, std::size_t piece) {
  bytes out;
  auto f = fs.try_open(path);
  EXPECT_TRUE(f) << text(path);
  if (!f) {
    return out;
  }
  bytes room(piece);
  for (;;) {
    const auto n = f->try_read(room);
    EXPECT_TRUE(n) << text(path);
    if (!n || *n == 0) {
      return out;
    }
    for (const std::byte b : span<const std::byte>(room).first(*n)) {
      out.push_back(b);
    }
  }
}
std::string text_of(const filesystem_ref &fs, string_view path) {
  const bytes b = contents(fs, path, 7);
  std::string s;
  for (const std::byte c : b) {
    s.push_back(std::to_integer<char>(c));
  }
  return s;
}
std::vector<std::string> names(const filesystem_ref &fs, string_view path) {
  std::vector<std::string> out;
  auto d = fs.try_open_dir(path);
  EXPECT_TRUE(d) << text(path);
  if (d) {
    auto entries = d->entries();
    for (const auto &e : entries) {
      EXPECT_TRUE(e);
      if (!e) {
        break;
      }
      const char kind = e->type == file_type::directory ? 'd' : e->type == file_type::symlink ? 'l' : 'f';
      out.push_back(kind + text(e->name_view()));
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}
using list = std::vector<std::string>;

TEST(Iso9660, RockRidge) {
  const bytes data = image("rock");
  for (const std::size_t block_size : {std::size_t{2048}, std::size_t{512}}) { // of a CD drive, of anything else
    structo::hw::read_only_ram_disk disk(span<const std::byte>(data), block_size);
    bytes block(block_size);
    iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
    ASSERT_TRUE(cd.mount());
    EXPECT_EQ(cd.names(), iso_names::rock_ridge);
    EXPECT_EQ(cd.label(), "TREE");
    EXPECT_EQ(cd.block_size(), 2048U);
    EXPECT_EQ(cd.size_bytes(), data.size());
    const filesystem_ref fs(cd);
    EXPECT_TRUE(fs.is_read_only());
    EXPECT_EQ(fs.try_statfs().value().block_size, 2048U);
    EXPECT_EQ(names(fs, "/"), (list{"dboot", "dd", "dmany", "fempty", "fhello.txt", "fholes.bin", "labs", "ldirlink",
                                    "lloop-a", "lloop-b", "lrel"}));
    EXPECT_EQ(names(fs, "/many").size(), 30U); // in more than one sector
    EXPECT_EQ(names(fs, "/dirlink"), names(fs, "/boot"));
    EXPECT_EQ(text_of(fs, "/hello.txt"), "hello");
    EXPECT_EQ(text_of(fs, "/rel"), "hello");
    EXPECT_EQ(text_of(fs, "/dirlink/../dirlink/./up"), "hello");
    EXPECT_EQ(text_of(fs, "/d/e/deep.txt"), "deep content");
    EXPECT_EQ(text_of(fs, "/many/file-with-a-longish-name-29.txt"), "x");
    EXPECT_EQ(text_of(fs, "/empty"), "");
    for (const std::size_t piece : {std::size_t{100000}, std::size_t{777}, std::size_t{4096}}) {
      EXPECT_EQ(contents(fs, "/boot/kernel.bin", piece), kernel(0, 40000));
      EXPECT_EQ(contents(fs, "/abs", piece), kernel(0, 5000));
    }
    EXPECT_EQ(fs.try_stat("/loop-a").error(), error::invalid_argument);
    EXPECT_EQ(fs.try_stat("/nothing").error(), error::not_found);
    EXPECT_EQ(fs.try_stat("/HELLO.TXT").error(), error::not_found);
    EXPECT_FALSE(fs.try_open("/boot"));
    EXPECT_EQ(fs.try_open("/new", open_flags::write | open_flags::create).error(), error::permission_denied);
    const auto none = cd.boot_image(0);
    EXPECT_TRUE(none && !none->has_value());
    EXPECT_EQ(cd.open_count(), 0U);
  }
}

TEST(Iso9660, DeepDirectoriesAndLongLinks) {
  const bytes data = image("deep");
  structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
  bytes block(2048);
  iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
  ASSERT_TRUE(cd.mount());
  const filesystem_ref fs(cd);
  EXPECT_EQ(names(fs, "/1/2/3/4/5/6/7"), (list{"d8"})); // moved elsewhere, as ISO 9660 allows only 8 levels
  EXPECT_EQ(names(fs, "/rr_moved"), list{});
  EXPECT_EQ(names(fs, "/1/2/3/4/5/6/7/8/9"), (list{"fbottom", "ltop"}));
  EXPECT_EQ(text_of(fs, "/1/2/3/4/5/6/7/8/9/bottom"), "bottom");
  EXPECT_EQ(text_of(fs, "/1/2/3/4/5/6/7/8/9/top"), "ąę");
  EXPECT_EQ(text_of(fs, "/long"), "ąę"); // its record goes on somewhere else
}

TEST(Iso9660, PlainNames) {
  const bytes data = image("plain");
  structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
  bytes block(2048);
  iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
  ASSERT_TRUE(cd.mount());
  EXPECT_EQ(cd.names(), iso_names::plain);
  const filesystem_ref fs(cd);
  EXPECT_EQ(names(fs, "/"), (list{"ddir", "fa.bin", "fb.bin", "fza______.txt"}));
  EXPECT_EQ(names(fs, "/dir"), (list{"fnoext"}));
  EXPECT_EQ(contents(fs, "/a.bin", 1000), kernel(0, 3000));
}

/** @brief Where @p what is in @p data, which has it. */
std::size_t find(const bytes &data, string_view what) {
  const auto at = string_view::from_bytes(span<const std::byte>(data)).find(what);
  EXPECT_NE(at, string_view::npos);
  return at;
}

TEST(Iso9660, Joliet) {
  bytes data = image("joliet");
  {
    structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
    bytes block(2048);
    iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
    ASSERT_TRUE(cd.mount());
    EXPECT_EQ(cd.names(), iso_names::joliet);
    const filesystem_ref fs(cd);
    EXPECT_EQ(names(fs, "/"), (list{"dDIR", "fA.BIN", "fB.BIN", "fZażółć.txt"}));
    EXPECT_EQ(text_of(fs, "/DIR/NOEXT"), "x");
    EXPECT_EQ(text_of(fs, "/Zażółć.txt"), "utf");
  }
  // Two letters become one beyond the first 65536, and the next one half of such a letter.
  const std::size_t at = find(data, string_view("\x01\x7C\0\xF3", 4)); // żó
  constexpr reloco::array<unsigned char, 6> smile{{0xD8, 0x3D, 0xDE, 0x00, 0xDE, 0x00}};
  for (std::size_t i = 0; i < smile.size(); ++i) {
    data.at(at + i) = std::byte{smile[i]};
  }
  structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
  bytes block(2048);
  iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
  ASSERT_TRUE(cd.mount());
  EXPECT_EQ(text_of(filesystem_ref(cd), "/Za\xF0\x9F\x98\x80\xEF\xBF\xBDć.txt"), "utf");
}

TEST(Iso9660, FilesInParts) {
  // As if B.BIN were the rest of A.BIN, as for files of 4 GiB and more.
  bytes data = image("plain");
  const std::size_t record = find(data, "A.BIN;1") - 33;
  data.at(record + 25) |= std::byte{0x80};
  structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
  bytes block(2048);
  iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
  ASSERT_TRUE(cd.mount());
  const filesystem_ref fs(cd);
  EXPECT_EQ(names(fs, "/"), (list{"ddir", "fa.bin", "fza______.txt"}));
  for (const std::size_t piece : {std::size_t{10000}, std::size_t{700}, std::size_t{4096}}) {
    EXPECT_EQ(contents(fs, "/a.bin", piece), kernel(0, 5000));
  }
  auto f = fs.try_open("/a.bin");
  ASSERT_TRUE(f);
  for (const std::size_t at : {std::size_t{4000}, std::size_t{2995}, std::size_t{10}, std::size_t{3000}}) {
    bytes room(10);
    const auto n = f->try_read(at, room);
    ASSERT_TRUE(n);
    EXPECT_EQ(room, kernel(at, 10)) << at;
  }
}

TEST(Iso9660, WhatIsNotRead) {
  bytes data = image("plain");
  const std::size_t record = find(data, "A.BIN;1") - 33;
  data.at(record + 26) = std::byte{1}; // interleaved
  {
    structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
    bytes block(2048);
    iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
    ASSERT_TRUE(cd.mount());
    const filesystem_ref fs(cd);
    auto f = fs.try_open("/a.bin");
    ASSERT_TRUE(f);
    bytes room(10);
    EXPECT_EQ(f->try_read(room).error(), error::unsupported_operation);
    EXPECT_EQ(contents(fs, "/b.bin", 1000), kernel(3000, 2000));
  }
  bytes block(2048);
  {
    structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
    iso9660_filesystem cd(structo::hw::block_device_ref(disk), span<std::byte>(block).first(512)); // too small
    EXPECT_EQ(cd.mount().error(), error::invalid_argument);
  }
  {
    structo::hw::read_only_ram_disk cut(span<const std::byte>(data).first(std::size_t{16} * 2048), 2048);
    iso9660_filesystem cd(structo::hw::block_device_ref(cut), block);
    EXPECT_EQ(cd.mount().error(), error::invalid_argument);
  }
  const bytes empty(100000 / 2048 * 2048);
  structo::hw::read_only_ram_disk disk(span<const std::byte>(empty), 2048);
  iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
  EXPECT_EQ(cd.mount().error(), error::invalid_argument);
}

TEST(Iso9660, BootImages) {
  bytes data = image("boot");
  std::size_t catalog = 0;
  {
    structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
    bytes block(2048);
    iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
    ASSERT_TRUE(cd.mount());
    const auto bios = cd.boot_image(0);
    ASSERT_TRUE(bios && bios->has_value());
    EXPECT_EQ((*bios)->platform, iso_platform::bios);
    EXPECT_TRUE((*bios)->bootable);
    EXPECT_EQ((*bios)->media, 0U);
    EXPECT_EQ((*bios)->load_segment, 0U);
    EXPECT_EQ((*bios)->load_bytes, 2048U);
    EXPECT_EQ(string_view::from_bytes(span<const std::byte>(data).subspan((*bios)->offset, 5)), "start");
    const auto efi = cd.boot_image(1);
    ASSERT_TRUE(efi && efi->has_value());
    EXPECT_EQ((*efi)->platform, iso_platform::efi);
    EXPECT_EQ((*efi)->load_bytes, 6144U);
    EXPECT_EQ(string_view::from_bytes(span<const std::byte>(data).subspan((*efi)->offset, 3)), "efi");
    const auto none = cd.boot_image(2);
    EXPECT_TRUE(none && !none->has_value());
  }
  // The list has a checksum over its beginning.
  while (data.at(catalog) != std::byte{1} || data.at(catalog + 30) != std::byte{0x55}) {
    catalog += 2048;
  }
  data.at(catalog + 4) = std::byte{7};
  structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
  bytes block(2048);
  iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
  ASSERT_TRUE(cd.mount());
  const auto bad = cd.boot_image(0);
  EXPECT_EQ(bad.error(), error::bad_message);
}

/** @brief Opens and reads what there is, whatever it is: nothing may be read or written where it does not belong. */
void read_all(const filesystem_ref &fs, string_view path, int depth) {
  list all;
  {
    auto d = fs.try_open_dir(path);
    if (!d) {
      return;
    }
    auto entries = d->entries();
    for (const auto &e : entries) {
      if (!e || all.size() == 12) {
        break;
      }
      all.push_back(text(path) + "/" + text(e->name_view()));
    }
  }
  bytes room(5000);
  for (const std::string &name : all) {
    if (depth != 0) {
      read_all(fs, name, depth - 1);
    }
    auto f = fs.try_open(name);
    if (!f) {
      continue;
    }
    const auto info = f->try_stat();
    ASSERT_TRUE(info);
    for (const std::uint64_t at : {std::uint64_t{0}, info->size / 2, info->size - 1}) {
      const auto n = f->try_read(at, room);
      EXPECT_TRUE(!n || *n <= room.size());
    }
  }
}

TEST(Iso9660, SurvivesDamage) {
  std::uint32_t random = 1;
  const auto next = [](std::uint32_t &r, std::size_t below) {
    r = r * 1664525U + 1013904223U;
    return static_cast<std::size_t>(r >> 8U) % below;
  };
  bytes block(2048);
  for (const auto &i : test_images::iso_images) {
    bytes data = image(i.name);
    for (int round = 0; round < 300; ++round) {
      const std::size_t at = 16 * 2048U + next(random, std::min<std::size_t>(data.size(), 80000) - 16 * 2048U);
      const std::byte before = data.at(at);
      data.at(at) = static_cast<std::byte>(next(random, 256));
      {
        structo::hw::read_only_ram_disk disk(span<const std::byte>(data), 2048);
        iso9660_filesystem cd(structo::hw::block_device_ref(disk), block);
        if (cd.mount()) {
          read_all(filesystem_ref(cd), "/", 2);
          for (std::size_t n = 0; n < 4; ++n) {
            (void)cd.boot_image(n);
          }
        }
      }
      data.at(at) = before;
    }
  }
}

} // namespace
