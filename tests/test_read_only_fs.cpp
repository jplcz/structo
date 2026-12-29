// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// fs/squashfs.hpp, fs/erofs.hpp and fs/cpio.hpp: images of the same tree, made by the usual tools.

#include "read_only_fs_images.hpp"

#include <structo/fs/block_decompressor.hpp>
#include <structo/fs/cpio.hpp>
#include <structo/fs/erofs.hpp>
#include <structo/fs/filesystem_ref.hpp>
#include <structo/fs/squashfs.hpp>
#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/ram_disk.hpp>

#include <reloco/array.hpp>
#include <reloco/cpio.hpp>
#include <reloco/data_event.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/xz.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace structo::fs;
using reloco::error;
using reloco::span;
using reloco::string_view;
using bytes = std::vector<std::byte>;
using all_codecs = block_decompressor<block_codec::zlib, block_codec::deflate, block_codec::lz4, block_codec::xz,
                                      block_codec::lzma, block_codec::zstd>;

/** @brief One of the images, with zeros up to a whole block. */
bytes image(string_view name) {
  bytes packed;
  for (const unsigned char c : test_images::read_only_images_xz) {
    packed.push_back(static_cast<std::byte>(c));
  }
  bytes all(test_images::read_only_images_size);
  reloco::lzma_workspace work;
  const auto r = reloco::xz_decompress(packed, all, work);
  EXPECT_TRUE(r && r->produced == all.size());
  std::size_t at = 0;
  bytes out;
  for (const auto &i : test_images::read_only_images) {
    if (i.name == name) {
      for (const std::byte b : span<const std::byte>(all).subspan(at, i.size)) {
        out.push_back(b);
      }
    }
    at += i.size;
  }
  EXPECT_FALSE(out.empty());
  return out;
}
bytes whole_blocks(bytes b) {
  b.resize((b.size() + 511) / 512 * 512);
  return b;
}
std::string text(string_view v) {
  std::string s;
  for (const char c : v) {
    s.push_back(c);
  }
  return s;
}
bytes kernel(std::size_t size) {
  bytes b;
  for (std::size_t i = 0; i < size; ++i) {
    b.push_back(static_cast<std::byte>((i * 7 + i / 251) & 255U));
  }
  return b;
}
bytes holes() {
  bytes b(30000);
  for (std::size_t i = 0; i < b.size(); ++i) {
    b.at(i) = i < 1000 ? std::byte{'A'} : i >= 20000 && i < 20100 ? std::byte{'B'} : std::byte{0};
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
std::vector<std::string> names(const filesystem_ref &fs, string_view path) {
  std::vector<std::string> out;
  auto d = fs.try_open_dir(path);
  EXPECT_TRUE(d);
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

void check_tree(const filesystem_ref &fs) {
  EXPECT_TRUE(fs.is_read_only());
  EXPECT_EQ(names(fs, "/"), (std::vector<std::string>{"dboot", "dd", "dmany", "fempty", "fhello.txt", "fholes.bin",
                                                      "labs", "ldirlink", "lloop-a", "lloop-b", "lrel"}));
  EXPECT_EQ(names(fs, "/many").size(), 30U);
  EXPECT_EQ(names(fs, "/dirlink/"), names(fs, "/boot"));

  EXPECT_EQ(contents(fs, "/empty", 10).size(), 0U);
  EXPECT_EQ(contents(fs, "/hello.txt", 3).size(), 5U);
  EXPECT_EQ(contents(fs, "rel", 100).size(), 5U);
  EXPECT_EQ(contents(fs, "/boot/up", 100).size(), 5U);
  EXPECT_EQ(contents(fs, "/dirlink/../dirlink/./up", 100).size(), 5U);
  EXPECT_EQ(contents(fs, "/d/e/../../../d/e/deep.txt", 100).size(), 12U);
  EXPECT_EQ(contents(fs, "/many/file-with-a-longish-name-29.txt", 100).size(), 1U);
  for (const std::size_t piece : {std::size_t{100000}, std::size_t{777}, std::size_t{4096}}) {
    EXPECT_EQ(contents(fs, "/boot/kernel.bin", piece), kernel(40000)) << piece;
    EXPECT_EQ(contents(fs, "/abs", piece), kernel(5000)) << piece;
    EXPECT_EQ(contents(fs, "/holes.bin", piece), holes()) << piece;
  }
  {
    auto f = fs.try_open("/boot/kernel.bin");
    ASSERT_TRUE(f);
    const bytes want = kernel(40000);
    for (const std::size_t at : {std::size_t{39990}, std::size_t{20000}, std::size_t{16383}, std::size_t{0}}) {
      reloco::array<std::byte, 20> room{};
      const auto n = f->try_read(at, room);
      ASSERT_TRUE(n);
      EXPECT_EQ(*n, std::min<std::size_t>(20, want.size() - at));
      EXPECT_TRUE(room.as_span().first(*n).equals(span<const std::byte>(want).subspan(at, *n)));
    }
    EXPECT_EQ(f->try_read(40000, span<std::byte>()).value(), 0U);
  }

  const auto kernel_info = fs.try_stat("/boot/kernel.bin");
  ASSERT_TRUE(kernel_info);
  EXPECT_EQ(kernel_info->size, 40000U);
  EXPECT_TRUE(fs.try_stat("/").value().is_directory());
  EXPECT_EQ(fs.try_stat("/nothing").error(), error::not_found);
  EXPECT_EQ(fs.try_stat("/hello.txt/x").error(), error::invalid_argument);
  EXPECT_EQ(fs.try_stat("/loop-a").error(), error::invalid_argument);
  EXPECT_FALSE(fs.try_open("/boot"));
  EXPECT_FALSE(fs.try_open_dir("/hello.txt"));
  EXPECT_EQ(fs.try_open("/new", open_flags::write | open_flags::create).error(), error::permission_denied);
}

class CompressedImage : public ::testing::TestWithParam<const char *> {};

TEST_P(CompressedImage, HasTheTree) {
  const string_view name = GetParam();
  const bytes disk_bytes = whole_blocks(image(name));
  structo::hw::read_only_ram_disk disk(span<const std::byte>(disk_bytes), 512);
  all_codecs unpack;
  bytes block(512);
  bytes packed(16384 + erofs_packed_extra);
  bytes plain(131072);
  const compressed_room room{block, packed, plain};
  if (name.starts_with("squash")) {
    squashfs_filesystem fs(structo::hw::block_device_ref(disk), room, unpack);
    ASSERT_TRUE(fs.mount());
    EXPECT_LE(fs.size_bytes(), disk_bytes.size());
    const filesystem_ref ref(fs);
    check_tree(ref);
    EXPECT_EQ(ref.try_statfs().value().block_size, fs.block_size());
    EXPECT_EQ(fs.open_count(), 0U);
  } else {
    erofs_filesystem fs(structo::hw::block_device_ref(disk), room, unpack);
    ASSERT_TRUE(fs.mount());
    const filesystem_ref ref(fs);
    check_tree(ref);
    EXPECT_EQ(ref.try_statfs().value().block_size, fs.block_size());
    EXPECT_EQ(fs.open_count(), 0U);
  }
}
INSTANTIATE_TEST_SUITE_P(Squashfs, CompressedImage,
                         ::testing::Values("squash_gzip", "squash_xz", "squash_lz4", "squash_zstd", "squash_raw"));
INSTANTIATE_TEST_SUITE_P(Erofs, CompressedImage,
                         ::testing::Values("erofs_plain", "erofs_chunks", "erofs_lz4", "erofs_lz4old", "erofs_lz4c",
                                           "erofs_lzma", "erofs_deflate", "erofs_zstd", "erofs_dedupe"));

TEST(CpioFilesystem, HasTheTree) {
  const bytes archive = image("cpio");
  const auto count = cpio_filesystem::count_nodes(archive);
  ASSERT_TRUE(count);
  std::vector<cpio_node> nodes(*count);
  cpio_filesystem fs(archive, nodes);
  ASSERT_TRUE(fs.mount());
  EXPECT_LE(fs.node_count(), *count);
  check_tree(filesystem_ref(fs));
  const auto view = fs.view("/dirlink/tail.bin");
  ASSERT_TRUE(view);
  const bytes want = kernel(5000);
  EXPECT_TRUE(view->equals(want));
  EXPECT_EQ(fs.view("/boot").error(), error::invalid_argument);
}

void add(reloco::cpio_writer &w, string_view name, std::uint32_t mode, string_view data, std::uint32_t inode = 0,
         std::uint32_t links = 1) {
  reloco::cpio_entry e;
  e.name = name;
  e.mode = mode;
  e.inode = inode;
  e.links = links;
  ASSERT_TRUE(w.add(e, data.as_bytes()));
}
std::string text_of(cpio_filesystem &fs, string_view path) {
  const auto v = fs.view(path);
  return v ? text(string_view::from_bytes(*v)) : std::string("(none)");
}

TEST(CpioFilesystem, ArchivesInARow) {
  constexpr std::uint32_t file = reloco::cpio_mode::file | 0644U;
  bytes archive(4096);
  std::size_t size = 0;
  {
    reloco::buffer_sink sink(archive);
    {
      reloco::cpio_writer w(sink);
      add(w, "usr/lib/old", file, "old"); // without its directories
      add(w, "lib", reloco::cpio_mode::symbolic_link | 0777U, "usr/lib");
      add(w, "a", file, "", 5, 3); // three names of one file
      add(w, "b", file, "", 5, 3);
      add(w, "c", file, "shared", 5, 3);
      add(w, "config", file, "first");
      ASSERT_TRUE(w.finish());
    }
    {
      reloco::cpio_writer w(sink);
      add(w, "./config", file, "second");
      add(w, "lib/new", file, "new"); // through the link
      add(w, "a", file, "alone");
      ASSERT_TRUE(w.finish());
    }
    size = sink.size();
  }
  const span<const std::byte> all = span<const std::byte>(archive).first(size);
  std::vector<cpio_node> nodes(cpio_filesystem::count_nodes(all).value());
  {
    cpio_filesystem fs(all, nodes);
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(text_of(fs, "/config"), "second");
    EXPECT_EQ(text_of(fs, "/usr/lib/new"), "new");
    EXPECT_EQ(text_of(fs, "/lib/old"), "old");
    EXPECT_EQ(text_of(fs, "/a"), "alone");
    EXPECT_EQ(text_of(fs, "/b"), "shared");
    EXPECT_EQ(text_of(fs, "/c"), "shared");
  }
  cpio_filesystem few(all, span<cpio_node>(nodes).first(4));
  EXPECT_EQ(few.mount().error(), error::capacity_exceeded);
  cpio_filesystem cut(all.first(size - 200), nodes);
  EXPECT_EQ(cut.mount().error(), error::bad_message);
}

TEST(CpioFilesystem, RefusesStrangeNames) {
  constexpr std::uint32_t file = reloco::cpio_mode::file | 0644U;
  for (const string_view name : {string_view("../x"), string_view("f/x"), string_view("."), string_view("d")}) {
    bytes archive(2048);
    std::size_t size = 0;
    {
      reloco::buffer_sink sink(archive);
      reloco::cpio_writer w(sink);
      add(w, "f", file, "x");
      add(w, "d/y", file, "x");
      add(w, name, file, "x");
      ASSERT_TRUE(w.finish());
      size = sink.size();
    }
    std::vector<cpio_node> nodes(10);
    cpio_filesystem fs(span<const std::byte>(archive).first(size), nodes);
    EXPECT_EQ(fs.mount().error(), error::invalid_argument) << text(name);
  }
}

TEST(CompressedFilesystems, SayWhatIsMissing) {
  block_decompressor<block_codec::lz4> unpack;
  bytes block(512);
  bytes packed(16384 + erofs_packed_extra);
  bytes plain(131072);
  {
    const bytes disk_bytes = whole_blocks(image("squash_zstd"));
    structo::hw::read_only_ram_disk disk(span<const std::byte>(disk_bytes), 512);
    const structo::hw::block_device_ref dev(disk);
    {
      squashfs_filesystem fs(dev, {block, span<std::byte>(packed).first(100), plain}, unpack);
      EXPECT_EQ(fs.mount().error(), error::capacity_exceeded);
      EXPECT_EQ(fs.needs().packed, 16384U);
      EXPECT_EQ(fs.needs().plain, 16384U + 8192U);
      EXPECT_EQ(fs.codec(), block_codec::zstd);
    }
    {
      squashfs_filesystem fs(dev, {block, packed, plain}, unpack);
      EXPECT_EQ(fs.mount().error(), error::unsupported_operation); // no zstd
    }
    erofs_filesystem other(dev, {block, packed, plain}, unpack);
    EXPECT_EQ(other.mount().error(), error::invalid_argument);
    structo::hw::read_only_ram_disk cut(span<const std::byte>(disk_bytes).first(1024), 512);
    squashfs_filesystem fs(structo::hw::block_device_ref(cut), {block, packed, plain}, unpack);
    EXPECT_EQ(fs.mount().error(), error::invalid_argument);
  }
  const bytes disk_bytes = whole_blocks(image("erofs_lz4c"));
  structo::hw::read_only_ram_disk disk(span<const std::byte>(disk_bytes), 512);
  const structo::hw::block_device_ref dev(disk);
  erofs_filesystem fs(dev, {block, packed, {}}, unpack);
  ASSERT_TRUE(fs.mount());
  const filesystem_ref ref(fs);
  bytes room(40000);
  EXPECT_TRUE(ref.try_read_file("/boot/kernel.bin", room)); // whole pieces need no room of their own
  auto f = ref.try_open("/boot/kernel.bin");
  ASSERT_TRUE(f);
  EXPECT_EQ(f->try_read(100, span<std::byte>(room).first(10)).error(), error::capacity_exceeded);
}

TEST(CompressedFilesystems, OpenOnlySoMany) {
  const bytes disk_bytes = whole_blocks(image("erofs_plain"));
  structo::hw::read_only_ram_disk disk(span<const std::byte>(disk_bytes), 512);
  block_decompressor<> none;
  bytes block(512);
  erofs_filesystem fs(structo::hw::block_device_ref(disk), {block, {}, {}}, none);
  ASSERT_TRUE(fs.mount());
  const filesystem_ref ref(fs);
  {
    std::vector<structo::fs::file> open;
    for (std::size_t i = 0; i < erofs_filesystem::max_open_objects; ++i) {
      auto f = ref.try_open("/hello.txt");
      ASSERT_TRUE(f);
      open.push_back(std::move(*f));
    }
    EXPECT_EQ(ref.try_open("/hello.txt").error(), error::busy);
  }
  EXPECT_EQ(fs.open_count(), 0U);
  EXPECT_TRUE(ref.try_open("/hello.txt"));
}

/** @brief Opens and reads what there is, whatever it is: nothing may be read or written where it does not belong. */
void read_all(const filesystem_ref &fs, string_view path) {
  std::vector<std::string> all;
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

TEST(CompressedFilesystems, SurviveDamage) {
  all_codecs unpack;
  bytes block(512);
  bytes packed(16384 + erofs_packed_extra);
  bytes plain(131072);
  const compressed_room room{block, packed, plain};
  std::uint32_t random = 1;
  auto next = [&random](std::size_t below) {
    random = random * 1664525U + 1013904223U;
    return static_cast<std::size_t>(random >> 8U) % below;
  };
  for (const auto &i : test_images::read_only_images) {
    if (i.name == "cpio") {
      continue;
    }
    bytes disk_bytes = whole_blocks(image(i.name));
    const bool squash = i.name.starts_with("squash");
    for (int round = 0; round < 60; ++round) {
      // A byte of the superblock or the metadata, which is at the end of a squashfs and at the start of an EROFS.
      const std::size_t part = std::min<std::size_t>(disk_bytes.size(), 3000);
      const std::size_t at =
          round % 4 == 0 ? next(96) + (squash ? 0U : 1024U) : (squash ? disk_bytes.size() - part : 0U) + next(part);
      const std::byte before = disk_bytes.at(at);
      disk_bytes.at(at) = static_cast<std::byte>(next(256));
      {
        structo::hw::read_only_ram_disk disk(span<const std::byte>(disk_bytes), 512);
        const structo::hw::block_device_ref dev(disk);
        if (squash) {
          squashfs_filesystem fs(dev, room, unpack);
          if (fs.mount()) {
            read_all(filesystem_ref(fs), "/");
            read_all(filesystem_ref(fs), "/boot");
          }
        } else {
          erofs_filesystem fs(dev, room, unpack);
          if (fs.mount()) {
            read_all(filesystem_ref(fs), "/");
            read_all(filesystem_ref(fs), "/boot");
          }
        }
      }
      disk_bytes.at(at) = before;
    }
  }
}

} // namespace
