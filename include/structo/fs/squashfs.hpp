// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file squashfs.hpp
 * @brief `structo::fs::squashfs_filesystem`: reads squashfs 4.0, the compressed read-only filesystem of `mksquashfs`,
 * through `filesystem_ref`. Nothing is allocated.
 *
 * @code
 * static structo::fs::block_decompressor<structo::fs::block_codec::zstd> unpack;    // what the image was made with
 * static reloco::array<std::byte, 512> block;                                       // a block of the disk
 * static reloco::array<std::byte, 128 * 1024> packed;                               // a block of the filesystem
 * static reloco::array<std::byte, 136 * 1024> plain;                                // the same, and 8 KiB
 *
 * structo::fs::squashfs_filesystem root(part->as_block_device(), {block, packed, plain}, unpack);
 * if (auto ok = root.mount(); !ok) ...                                              // root.needs() has the sizes
 * structo::fs::filesystem_ref fs(root);
 * auto size = fs.try_read_file("/boot/vmlinuz", kernel);
 * @endcode
 *
 * - All compressors but LZO and the old LZMA: see `block_decompressor.hpp`.
 * - `mksquashfs -b 16K` makes images that need less memory here, and are a bit larger.
 * - Whole blocks go straight to where the caller wants them. Reading in smaller parts keeps the last block unpacked, so
 *   reading a file from its start to its end unpacks each block once.
 * - Symbolic links are followed. Owners, times and extended attributes are not shown.
 * - An image is not to be trusted more than its source: damage gives an error, never anything outside of the buffers,
 *   but nothing here notices changes. Check a signature first, or each block (reloco's `merkle_tree.hpp`).
 */

#include <structo/fs/block_decompressor.hpp>
#include <structo/fs/detail/tree_filesystem.hpp>
#include <structo/fs/filesystem_ref.hpp>
#include <structo/hw/block_device_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::fs {

namespace detail::squash {

inline constexpr std::size_t meta_size = 8192;
inline constexpr std::uint32_t none = 0xFFFFFFFFU;

/** @brief A place in the metadata: the block on the disk, and an offset in what that holds. */
struct place {
  std::uint64_t block{0};
  std::size_t offset{0};
};
struct node {
  file_type type{file_type::other};
  std::uint64_t size{0};
  std::uint64_t start{0};       // files: on the disk
  std::uint32_t fragment{none}; // files: where the end is
  std::uint32_t offset{0};      // files: in the fragment
  place more{};                 // files: the sizes of the blocks; links: the target; directories: the entries
  // Files: how far the sizes were read already, for the next read.
  std::uint64_t seen{0};
  std::uint64_t seen_start{0};
  place seen_more{};
};
struct cursor {
  bool begun{false};
  place at{};
  std::uint64_t left{0};  // bytes of the directory
  std::uint32_t count{0}; // entries behind the last header
  std::uint32_t block{0}; // of the inodes of those
};

class RELOCO_POINTER reader {
public:
  using node = squash::node;
  using cursor = squash::cursor;

  /** @brief All of these have to outlive it, as has the disk. */
  reader(hw::block_device_ref dev RELOCO_LIFETIMEBOUND, compressed_room room RELOCO_LIFETIMEBOUND,
         decompress_ref unpack RELOCO_LIFETIMEBOUND) noexcept
      : disk_(dev, room.block), room_(room), unpack_(unpack) {}

  /** @brief Reads the superblock; once, before anything else. `invalid_argument` for what is no squashfs 4.0,
   * `unsupported_operation` for a compressor that is not known here, `capacity_exceeded` if `needs()` is more than
   * there is. */
  [[nodiscard]] result<void> mount() noexcept {
    if (!disk_.usable()) {
      return reloco::unexpected(error::invalid_argument);
    }
    array<std::byte, 96> raw{};
    if (disk_.size() < raw.size()) {
      return reloco::unexpected(error::invalid_argument);
    }
    RELOCO_RETURN_IF_ERROR(disk_.read(0, raw));
    const span<const std::byte> b(raw);
    const auto log = u16(b, 22);
    block_size_ = u32(b, 12);
    if (u32(b, 0) != 0x73717368U || u16(b, 28) != 4 || log < 12 || log > 20 || block_size_ != 1U << log) {
      return reloco::unexpected(error::invalid_argument);
    }
    inodes_count_ = u32(b, 4);
    fragments_count_ = u32(b, 16);
    root_ = u64(b, 32);
    size_ = u64(b, 40);
    inodes_ = u64(b, 64);
    directories_ = u64(b, 72);
    fragments_ = u64(b, 80);
    if (size_ > disk_.size() || inodes_ >= size_ || directories_ >= size_) {
      return reloco::unexpected(error::invalid_argument); // cut off
    }
    switch (u16(b, 20)) {
    case 1:
      codec_ = block_codec::zlib;
      break;
    case 4:
      codec_ = block_codec::xz;
      break;
    case 5:
      codec_ = block_codec::lz4;
      break;
    case 6:
      codec_ = block_codec::zstd;
      break;
    default:
      return reloco::unexpected(error::unsupported_operation);
    }
    const compressed_sizes n = needs();
    if (room_.packed.size() < n.packed || room_.plain.size() < n.plain) {
      return reloco::unexpected(error::capacity_exceeded);
    }
    RELOCO_ASSIGN_OR_RETURN(const node top, load(root_));
    if (top.type != file_type::directory) {
      return reloco::unexpected(error::invalid_argument);
    }
    return {};
  }

  /** @brief How much room this image needs, after `mount` has read the superblock. */
  [[nodiscard]] compressed_sizes needs() const noexcept {
    return {disk_.block_size(), std::max<std::size_t>(block_size_, meta_size), block_size_ + meta_size};
  }
  [[nodiscard]] std::uint32_t block_size() const noexcept { return block_size_; }
  /** @brief How long the image is; what follows on the disk, such as a signature, does not belong to it. */
  [[nodiscard]] std::uint64_t size_bytes() const noexcept { return size_; }
  [[nodiscard]] block_codec codec() const noexcept { return codec_; }

private:
  static std::uint16_t u16(span<const std::byte> b, std::size_t at) noexcept { return le_at<std::uint16_t>(b, at); }
  static std::uint32_t u32(span<const std::byte> b, std::size_t at) noexcept { return le_at<std::uint32_t>(b, at); }
  static std::uint64_t u64(span<const std::byte> b, std::size_t at) noexcept { return le_at<std::uint64_t>(b, at); }

  // Metadata: blocks of up to 8 KiB, each behind its size. The last one stays at the start of `plain`.

  [[nodiscard]] RELOCO_NOINLINE result<void> load_meta(std::uint64_t at) noexcept {
    if (meta_at_ == at) {
      return {};
    }
    meta_at_.reset();
    array<std::byte, 2> head{};
    RELOCO_RETURN_IF_ERROR(read_disk(at, head));
    const std::uint16_t word = u16(head, 0);
    const std::size_t size = word & 0x7FFFU;
    if (size == 0 || size > meta_size) {
      return reloco::unexpected(error::io_error);
    }
    const span<std::byte> out = room_.plain.first(meta_size);
    if ((word & 0x8000U) != 0) {
      RELOCO_RETURN_IF_ERROR(read_disk(at + 2, out.first(size)));
      meta_size_ = size;
    } else {
      RELOCO_RETURN_IF_ERROR(read_disk(at + 2, room_.packed.first(size)));
      RELOCO_ASSIGN_OR_RETURN(meta_size_, unpack_(codec_, room_.packed.first(size), out));
    }
    meta_next_ = at + 2 + size;
    meta_at_ = at;
    return {};
  }
  /** @brief Reads from @p at on, also from one block into the next, and moves it. */
  [[nodiscard]] RELOCO_NOINLINE result<void> read_meta(place &at, span<std::byte> out) noexcept {
    while (!out.empty()) {
      RELOCO_RETURN_IF_ERROR(load_meta(at.block));
      if (at.offset >= meta_size_) {
        if (at.offset > meta_size_ || meta_size_ != meta_size) {
          return reloco::unexpected(error::io_error); // only the last block is shorter
        }
        at = {meta_next_, 0};
        continue;
      }
      const std::size_t n = std::min(meta_size_ - at.offset, out.size());
      out.first(n).copy_from(room_.plain.subspan(at.offset, n));
      at.offset += n;
      out = out.subspan(n);
    }
    return {};
  }
  [[nodiscard]] result<void> read_disk(std::uint64_t at, span<std::byte> out) noexcept {
    if (at > size_ || out.size() > size_ - at) {
      return reloco::unexpected(error::io_error);
    }
    return disk_.read(at, out);
  }

public:
  // What tree_filesystem needs.

  [[nodiscard]] std::uint64_t root() const noexcept { return root_; }

  [[nodiscard]] result<node> load(std::uint64_t id) noexcept {
    place at{inodes_ + (id >> 16U), static_cast<std::size_t>(id & 0xFFFFU)};
    if (at.block >= directories_) {
      return reloco::unexpected(error::io_error);
    }
    array<std::byte, 56> raw{};
    RELOCO_RETURN_IF_ERROR(read_meta(at, raw.as_span().first(16)));
    const std::uint16_t type = u16(raw, 0);
    const span<std::byte> rest = raw.as_span().subspan(16);
    node n;
    switch (type) {
    case 1: // a directory
      RELOCO_RETURN_IF_ERROR(read_meta(at, rest.first(16)));
      n.type = file_type::directory;
      n.size = u16(rest, 8);
      n.more = {directories_ + u32(rest, 0), u16(rest, 10)};
      return n;
    case 8: // with an index, and more
      RELOCO_RETURN_IF_ERROR(read_meta(at, rest.first(24)));
      n.type = file_type::directory;
      n.size = u32(rest, 4);
      n.more = {directories_ + u32(rest, 8), u16(rest, 18)};
      return n;
    case 2: // a file
      RELOCO_RETURN_IF_ERROR(read_meta(at, rest.first(16)));
      n.start = u32(rest, 0);
      n.fragment = u32(rest, 4);
      n.offset = u32(rest, 8);
      n.size = u32(rest, 12);
      break;
    case 9:
      RELOCO_RETURN_IF_ERROR(read_meta(at, rest.first(40)));
      n.start = u64(rest, 0);
      n.size = u64(rest, 8);
      n.fragment = u32(rest, 28);
      n.offset = u32(rest, 32);
      break;
    case 3: // a link
    case 10:
      RELOCO_RETURN_IF_ERROR(read_meta(at, rest.first(8)));
      n.type = file_type::symlink;
      n.size = u32(rest, 4);
      n.more = at;
      return n;
    default:
      if (type == 0 || type > 14) {
        return reloco::unexpected(error::io_error);
      }
      return n; // devices, pipes and sockets
    }
    n.type = file_type::regular;
    n.more = at;
    n.seen_more = at;
    n.seen_start = n.start;
    return n;
  }

  [[nodiscard]] result<std::size_t> read_link(node &n, span<char> out) noexcept {
    array<std::byte, 64> part{};
    place at = n.more;
    for (std::size_t done = 0; done < out.size();) {
      const span<std::byte> now = part.as_span().first(std::min(part.size(), out.size() - done));
      RELOCO_RETURN_IF_ERROR(read_meta(at, now));
      for (const std::byte b : now) {
        out[done++] = std::to_integer<char>(b);
      }
    }
    return out.size();
  }

  [[nodiscard]] RELOCO_NOINLINE result<optional<std::uint64_t>> next(node &dir, cursor &at, dir_entry &out) noexcept {
    if (!at.begun) {
      at.begun = true;
      at.at = dir.more;
      at.left = dir.size < 3 ? 0 : dir.size - 3; // the size counts "." and ".."
    }
    if (at.count == 0) {
      if (at.left < 12) {
        return optional<std::uint64_t>();
      }
      array<std::byte, 12> head{};
      RELOCO_RETURN_IF_ERROR(read_meta(at.at, head));
      at.left -= 12;
      at.count = u32(head, 0) + 1;
      at.block = u32(head, 4);
      if (at.count == 0 || at.count > 256) {
        return reloco::unexpected(error::io_error);
      }
    }
    array<std::byte, 8> fixed{};
    if (at.left < fixed.size()) {
      return reloco::unexpected(error::io_error);
    }
    RELOCO_RETURN_IF_ERROR(read_meta(at.at, fixed));
    const std::size_t length = std::size_t{u16(fixed, 6)} + 1;
    if (length > max_name_length || at.left - fixed.size() < length) {
      return reloco::unexpected(error::io_error);
    }
    RELOCO_RETURN_IF_ERROR(read_meta(at.at, name_room(out, length)));
    out.name_length = static_cast<std::uint8_t>(length);
    at.left -= fixed.size() + length;
    --at.count;
    const std::uint16_t type = u16(fixed, 4);
    out.type = type == 1   ? file_type::directory
               : type == 2 ? file_type::regular
               : type == 3 ? file_type::symlink
                           : file_type::other;
    return optional<std::uint64_t>(std::uint64_t{at.block} << 16U | u16(fixed, 0));
  }

  [[nodiscard]] result<std::size_t> read(node &n, std::uint64_t at, span<std::byte> out) noexcept {
    const std::uint64_t whole = n.fragment == none ? (n.size + block_size_ - 1) / block_size_ : n.size / block_size_;
    std::size_t done = 0;
    while (done < out.size()) {
      const std::uint64_t index = (at + done) / block_size_;
      const auto within = static_cast<std::size_t>((at + done) % block_size_);
      const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(block_size_, n.size - index * block_size_));
      const span<std::byte> to = out.subspan(done, std::min(size - within, out.size() - done));
      if (index < whole) {
        RELOCO_RETURN_IF_ERROR(find_block(n, index));
        RELOCO_RETURN_IF_ERROR(read_block(n, size, within, to));
      } else {
        RELOCO_RETURN_IF_ERROR(read_fragment(n, within, to));
      }
      done += to.size();
    }
    return done;
  }
  /** @brief Goes on, or back to the start, until the block @p index of @p n is the next in its notes. */
  [[nodiscard]] RELOCO_NOINLINE result<void> find_block(node &n, std::uint64_t index) noexcept {
    if (index < n.seen) {
      n.seen = 0;
      n.seen_start = n.start;
      n.seen_more = n.more;
    }
    array<std::byte, 64> words{};
    while (n.seen < index) {
      const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(words.size() / 4, index - n.seen));
      RELOCO_RETURN_IF_ERROR(read_meta(n.seen_more, words.as_span().first(count * 4)));
      for (std::size_t i = 0; i < count; ++i) {
        n.seen_start += u32(words, i * 4) & 0xFFFFFFU;
      }
      n.seen += count;
    }
    return {};
  }
  /** @brief The bytes from @p within on of the next block, which has @p size of them. */
  [[nodiscard]] RELOCO_NOINLINE result<void> read_block(const node &n, std::size_t size, std::size_t within,
                                                        span<std::byte> out) noexcept {
    array<std::byte, 4> word{};
    place at = n.seen_more;
    RELOCO_RETURN_IF_ERROR(read_meta(at, word));
    const std::uint32_t packed = u32(word, 0);
    if ((packed & 0xFFFFFFU) == 0) { // a hole
      out.fill(std::byte{0});
      return {};
    }
    return read_data(n.seen_start, packed, size, within, out);
  }
  [[nodiscard]] RELOCO_NOINLINE result<void> read_fragment(const node &n, std::size_t within,
                                                           span<std::byte> out) noexcept {
    if (n.fragment >= fragments_count_) {
      return reloco::unexpected(error::io_error);
    }
    array<std::byte, 16> raw{};
    RELOCO_RETURN_IF_ERROR(read_disk(fragments_ + std::uint64_t{n.fragment / 512} * 8, raw.as_span().first(8)));
    place at{u64(raw, 0), std::size_t{n.fragment % 512} * 16};
    RELOCO_RETURN_IF_ERROR(read_meta(at, raw));
    return read_data(u64(raw, 0), u32(raw, 8), 0, n.offset + within, out);
  }
  /** @brief What is packed at @p start as @p word says, from @p within on. It has @p size bytes, or any number if that
   * is 0. */
  [[nodiscard]] RELOCO_NOINLINE result<void> read_data(std::uint64_t start, std::uint32_t word, std::size_t size,
                                                       std::size_t within, span<std::byte> out) noexcept {
    const std::size_t packed = word & 0xFFFFFFU;
    if (packed == 0 || packed > block_size_ || within > block_size_) {
      return reloco::unexpected(error::io_error);
    }
    if ((word & 0x1000000U) != 0) { // as it is
      if (within > packed || out.size() > packed - within || (size != 0 && packed != size)) {
        return reloco::unexpected(error::io_error);
      }
      return read_disk(start + within, out);
    }
    const bool all = size != 0 && out.size() == size;
    if (!all && data_at_ == start) {
      return copy_data(within, out);
    }
    const span<std::byte> in = room_.packed.first(packed);
    RELOCO_RETURN_IF_ERROR(read_disk(start, in));
    if (all) {
      RELOCO_ASSIGN_OR_RETURN(const std::size_t got, unpack_(codec_, in, out));
      if (got != size) {
        return reloco::unexpected(error::io_error);
      }
      return {};
    }
    data_at_.reset();
    RELOCO_ASSIGN_OR_RETURN(data_size_, unpack_(codec_, in, room_.plain.subspan(meta_size, block_size_)));
    if (size != 0 && data_size_ != size) {
      return reloco::unexpected(error::io_error);
    }
    data_at_ = start;
    return copy_data(within, out);
  }
  [[nodiscard]] result<void> copy_data(std::size_t within, span<std::byte> out) const noexcept {
    if (within > data_size_ || out.size() > data_size_ - within) {
      return reloco::unexpected(error::io_error);
    }
    out.copy_from(room_.plain.subspan(meta_size).subspan(within, out.size()));
    return {};
  }

  byte_source disk_;
  compressed_room room_;
  decompress_ref unpack_;
  block_codec codec_{block_codec::zlib};
  std::uint32_t block_size_{0};
  std::uint32_t inodes_count_{0};
  std::uint32_t fragments_count_{0};
  std::uint64_t root_{0};
  std::uint64_t size_{0};
  std::uint64_t inodes_{0};
  std::uint64_t directories_{0};
  std::uint64_t fragments_{0};
  optional<std::uint64_t> meta_at_{};
  std::uint64_t meta_next_{0};
  std::size_t meta_size_{0};
  optional<std::uint64_t> data_at_{};
  std::size_t data_size_{0};
};

} // namespace detail::squash

/** @brief A squashfs image on a disk; see the file comment. */
class RELOCO_POINTER squashfs_filesystem : public detail::tree_filesystem<detail::squash::reader> {
public:
  /** @brief All of these have to outlive it, as has the disk. */
  squashfs_filesystem(hw::block_device_ref dev RELOCO_LIFETIMEBOUND, compressed_room room RELOCO_LIFETIMEBOUND,
                      decompress_ref unpack RELOCO_LIFETIMEBOUND) noexcept
      : tree_filesystem(detail::squash::reader(dev, room, unpack)) {}

  /** @brief Reads the superblock; once, before anything else. `invalid_argument` for what is no squashfs 4.0,
   * `unsupported_operation` for a compressor that is not known here, `capacity_exceeded` if `needs()` is more than
   * there is. */
  [[nodiscard]] reloco::result<void> mount() noexcept { return reader_.mount(); }
  /** @brief How much room this image needs, after `mount` has read the superblock. */
  [[nodiscard]] compressed_sizes needs() const noexcept { return reader_.needs(); }
  [[nodiscard]] std::uint32_t block_size() const noexcept { return reader_.block_size(); }
  /** @brief How long the image is; what follows on the disk, such as a signature, does not belong to it. */
  [[nodiscard]] std::uint64_t size_bytes() const noexcept { return reader_.size_bytes(); }
  [[nodiscard]] block_codec codec() const noexcept { return reader_.codec(); }
};

template <> struct filesystem_traits<squashfs_filesystem> : detail::tree_traits<squashfs_filesystem> {
  static reloco::result<filesystem_info> try_statfs(squashfs_filesystem &f) noexcept {
    return filesystem_info{f.block_size(), (f.size_bytes() + f.block_size() - 1) / f.block_size(), 0};
  }
};

} // namespace structo::fs
