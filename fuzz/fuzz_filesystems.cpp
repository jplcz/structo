// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Every filesystem over images of the usual tools with some of their bytes changed: all of the tree is walked, and the
// files are read.
//
// Input: one byte that picks the image, one for the size of the pieces that files are read in, then changes of four
// bytes each: where (three bytes, counted over what is not a hole in the image) and what to exclusive-or there. What
// these pick out of an image reaches the parsers' every corner, without the megabytes of an image in each input.
// Checks beyond "no crash": names and what was read keep to their limits; the same place gives the same bytes again.

#include "fuzz_common.hpp"

#include "../tests/ext4_test_images.hpp"
#include "../tests/fat_test_images.hpp"
#include "../tests/iso9660_images.hpp"
#include "../tests/read_only_fs_images.hpp"

#include <structo/fs/block_decompressor.hpp>
#include <structo/fs/cpio.hpp>
#include <structo/fs/erofs.hpp>
#include <structo/fs/ext4.hpp>
#include <structo/fs/fat.hpp>
#include <structo/fs/filesystem_ref.hpp>
#include <structo/fs/iso9660.hpp>
#include <structo/fs/squashfs.hpp>
#include <structo/hw/ram_disk.hpp>

#include <reloco/xz.hpp>

#include <string>
#include <utility>
#include <vector>

namespace {

using namespace structo::fs;
using reloco::span;
using reloco::string_view;
using structo_fuzz::check;
using bytes = std::vector<std::byte>;
using all_codecs = block_decompressor<block_codec::zlib, block_codec::deflate, block_codec::lz4, block_codec::xz,
                                      block_codec::lzma, block_codec::zstd>;

enum class kind : std::uint8_t { ext4, fat, iso, cpio, erofs, squash };

struct extent {
  std::size_t offset;
  std::size_t size;
};
struct image {
  kind what;
  std::vector<std::byte> data;
  std::vector<extent> used; // the parts that are no holes
  std::size_t used_size = 0;

  image(kind k, bytes d) : what(k), data(std::move(d)), used{{0, data.size()}}, used_size(data.size()) {}
  image(kind k, std::size_t size, span<const test_images::image_chunk> chunks)
      : what(k), data(test_images::expand(size, chunks)) {
    for (const auto &c : chunks) {
      used.push_back({c.offset, c.data.size()});
      used_size += c.data.size();
    }
  }
  /** The byte at @p n among those that are used. */
  std::byte &at(std::size_t n) RELOCO_LIFETIMEBOUND {
    n %= used_size;
    for (const extent &e : used) {
      if (n < e.size)
        return data.at(e.offset + n);
      n -= e.size;
    }
    return data.at(0);
  }
};

template <typename List>
void unpack(std::vector<image> &out, span<const unsigned char> packed, std::size_t size, const List &list,
            kind (*what)(string_view)) {
  bytes all(size);
  reloco::lzma_workspace work;
  const auto r = reloco::xz_decompress(packed.as_bytes(), all, work);
  check(r && r->produced == size, "the images unpack");
  std::size_t at = 0;
  for (const auto &i : list) {
    const auto part = span<const std::byte>(all).subspan(at, i.size);
    bytes one(part.begin(), part.end());
    one.resize((one.size() + 511) / 512 * 512);
    out.emplace_back(what(i.name), std::move(one));
    at += i.size;
  }
}

std::vector<image> make_images() {
  using namespace test_images;
  std::vector<image> all;
  all.emplace_back(kind::ext4, ext4_image_size, ext4_a);
  all.emplace_back(kind::ext4, ext4_image_size, ext4_b);
  all.emplace_back(kind::ext4, ext4_image_size, ext4_c);
  all.emplace_back(kind::ext4, ext4_image_size, ext4_d);
  all.emplace_back(kind::fat, fat12_image_size, fat12_image);
  all.emplace_back(kind::fat, fat16_image_size, fat16_image);
  all.emplace_back(kind::fat, fat32_image_size, fat32_image);
  unpack(all, iso_images_xz, iso_images_size, iso_images, [](string_view) { return kind::iso; });
  unpack(all, read_only_images_xz, read_only_images_size, read_only_images, [](string_view name) {
    return name == "cpio" ? kind::cpio : name.starts_with("erofs") ? kind::erofs : kind::squash;
  });
  return all;
}

std::string join(const std::string &dir, string_view name) {
  std::string s = dir;
  if (s.empty() || s.back() != '/')
    s.push_back('/');
  for (const char c : name)
    s.push_back(c);
  return s;
}

void read_file(const filesystem_ref &fs, string_view path, std::size_t piece) {
  auto f = fs.try_open(path);
  if (!f)
    return;
  (void)f->try_stat();
  bytes room(piece);
  for (int reads = 0; reads < 10; ++reads) {
    const auto n = f->try_read(room);
    if (!n)
      break;
    check(*n <= room.size(), "a read stays within its buffer");
    if (*n == 0)
      break;
  }
  const auto n = f->try_read(1000, room); // backwards
  if (n) {
    bytes again(piece);
    const auto m = f->try_read(1000, again);
    check(m && *m == *n && span<const std::byte>(again).first(*n).equals(span<const std::byte>(room).first(*n)),
          "the same place, the same bytes");
  }
}

void walk(const filesystem_ref &fs, std::size_t piece) {
  (void)fs.try_statfs();
  std::vector<std::string> dirs{"/"};
  int budget = 40;
  for (std::size_t at = 0; at < dirs.size() && at < 12; ++at) {
    const std::string dir = dirs.at(at);
    auto d = fs.try_open_dir(dir);
    if (!d)
      continue;
    auto entries = d->entries();
    for (const auto &e : entries) {
      if (!e || --budget <= 0)
        break;
      const string_view name = e->name_view();
      check(name.size() <= max_name_length, "a name is as long as names may be");
      const std::string path = join(dir, name);
      (void)fs.try_stat(path);
      if (e->type == file_type::directory)
        dirs.push_back(path);
      else
        read_file(fs, path, piece);
    }
  }
  for (const char *path : {"/hello.txt", "/abs", "/loop-a", "/dirlink/kernel", "/many/../hello.txt", "/no/such"})
    read_file(fs, path, piece);
}

template <typename Fs> void mount_and_walk(Fs &&fs, std::size_t piece) {
  if (fs.mount())
    walk(filesystem_ref(fs), piece);
}

void run(span<const std::byte> data) {
  static std::vector<image> images = make_images();
  structo_fuzz::input in(data);
  image &img = images.at(in.byte() % images.size());
  const std::size_t sizes = in.byte();
  const std::size_t piece = 1 + (sizes & 15U) * 577;

  struct change {
    std::size_t at;
    std::byte with;
  };
  std::vector<change> changes;
  while (in.size() >= 4 && changes.size() < 64) {
    const auto at = static_cast<std::size_t>(in.number(3));
    const change c{at, static_cast<std::byte>(in.byte())};
    img.at(c.at) ^= c.with;
    changes.push_back(c);
  }

  {
    structo::hw::read_only_ram_disk disk(span<const std::byte>(img.data), img.what == kind::iso ? 2048 : 512);
    const structo::hw::block_device_ref dev(disk);
    bytes scratch(img.what == kind::ext4 ? 4096 : img.what == kind::iso ? 2048 : 512);
    static bytes block(512), packed(std::size_t{1} << 20U), plain(std::size_t{1} << 20U);
    static all_codecs codecs;
    const compressed_room room{block, packed, plain};
    switch (img.what) {
    case kind::ext4:
      if (auto fs = ext4_filesystem::try_mount(dev, scratch))
        walk(filesystem_ref(*fs), piece);
      break;
    case kind::fat:
      if (auto fs = fat_filesystem::try_mount(dev, scratch))
        walk(filesystem_ref(*fs), piece);
      break;
    case kind::iso:
      mount_and_walk(iso9660_filesystem(dev, scratch), piece);
      break;
    case kind::cpio: {
      const span<const std::byte> archive(img.data);
      const auto n = cpio_filesystem::count_nodes(archive);
      std::vector<cpio_node> nodes(n && *n < 4096 ? *n : 64);
      mount_and_walk(cpio_filesystem(archive, nodes), piece);
      break;
    }
    case kind::erofs:
      mount_and_walk(erofs_filesystem(dev, room, codecs), piece);
      break;
    case kind::squash:
      mount_and_walk(squashfs_filesystem(dev, room, codecs), piece);
      break;
    }
  }

  for (const change &c : changes) // for the next input
    img.at(c.at) ^= c.with;
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
