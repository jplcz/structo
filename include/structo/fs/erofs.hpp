// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file erofs.hpp
 * @brief `structo::fs::erofs_filesystem`: reads EROFS, the read-only filesystem of `mkfs.erofs`, compressed or not,
 * through `filesystem_ref`. Nothing is allocated.
 *
 * @code
 * static structo::fs::block_decompressor<structo::fs::block_codec::lz4> unpack;      // what the image was made with
 * static reloco::array<std::byte, 512> block;                                        // a block of the disk
 * static reloco::array<std::byte, 16 * 1024 + erofs_packed_extra> packed;            // mkfs.erofs -C16384
 * static reloco::array<std::byte, 64 * 1024> plain;                                  // --max-extent-bytes=65536
 *
 * structo::fs::erofs_filesystem root(part->as_block_device(), {block, packed, plain}, unpack);
 * if (auto ok = root.mount(); !ok) ...
 * structo::fs::filesystem_ref fs(root);
 * auto size = fs.try_read_file("/boot/vmlinuz", kernel);
 * @endcode
 *
 * - Room: `packed` holds the largest packed piece, that is `-C` of `mkfs.erofs` (or the size of a block, if that was
 * not given), and `erofs_packed_extra`. `plain` holds the largest piece when it is unpacked, which `--max-extent-bytes`
 *   limits. What is unpacked whole goes straight to where the caller wants it, without `plain`. The file that
 *   `-Efragments` makes of the ends of others has large pieces, so give `--max-extent-bytes` with it. With too little
 *   room a read gives `capacity_exceeded`. An image that is not compressed needs neither, and no `unpack`.
 * - Supported: LZ4, LZMA, DEFLATE and Zstandard; files in chunks (`--chunksize`); `-Eztailpacking`, `-Efragments` and
 *   `-Eall-fragments`; `-Ededupe`, but with LZMA only for what is used whole; compressed directories. Not supported:
 *   more than one device, a separate or compressed area for metadata (`-m`), addresses of 48 bits, and LZ4
 * images of Linux before 5.4.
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
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::fs {

/** @brief What `compressed_room::packed` needs beyond the largest packed piece of an `erofs_filesystem`. */
inline constexpr std::size_t erofs_packed_extra = 13; // the header of an .lzma file

namespace detail::ero {

enum class layout : std::uint8_t { plain = 0, packed_full = 1, inlined = 2, packed_compact = 3, chunks = 4 };

struct node {
  file_type type{file_type::other};
  std::uint64_t size{0};
  layout how{layout::plain};
  std::uint64_t behind{0}; // where the inode and its attributes end
  std::uint32_t start{0};  // the first block, or the format of chunks
  // Compressed files:
  bool in_packed{false}; // all of it is a fragment
  std::uint16_t advise{0};
  std::uint8_t codecs{0};
  std::uint8_t cluster_bits{0};
  std::uint64_t tail{0}; // the place of the fragment, or the size of the end that is behind the index
};
struct cursor {
  std::uint64_t block{0};
  std::uint32_t index{0};
};

/** @brief What the index says about one logical cluster. */
struct cluster {
  enum kind : std::uint8_t { raw = 0, head1 = 1, behind = 2, head2 = 3 };
  kind type{raw};
  bool partial{false};
  std::uint32_t offset{0}; // where the piece begins in this cluster
  std::uint32_t block{0};
  std::uint32_t back{0};   // to the cluster with the head, or one on the way
  std::uint32_t blocks{0}; // of the packed piece, if the cluster has that instead
};
/** @brief A piece that is packed for itself. */
struct extent {
  std::uint64_t at{0};
  std::uint64_t size{0};
  std::uint64_t packed_at{0};
  std::size_t packed_size{0};
  cluster::kind type{cluster::raw};
  bool fragment{false}; // packed_at is in the inode of fragments
  bool partial{false};
};

inline constexpr std::uint16_t advise_compact_2b = 1;
inline constexpr std::uint16_t advise_extents = 1; // with the full index
inline constexpr std::uint16_t advise_big1 = 2;
inline constexpr std::uint16_t advise_big2 = 4;
inline constexpr std::uint16_t advise_inline = 8;
inline constexpr std::uint16_t advise_interlaced = 16;
inline constexpr std::uint16_t advise_fragment = 32;

class RELOCO_POINTER reader {
public:
  using node = ero::node;
  using cursor = ero::cursor;

  /** @brief All of these have to outlive it, as has the disk. */
  reader(hw::block_device_ref dev RELOCO_LIFETIMEBOUND, compressed_room room RELOCO_LIFETIMEBOUND,
         decompress_ref unpack RELOCO_LIFETIMEBOUND) noexcept
      : disk_(dev, room.block), room_(room), unpack_(unpack) {}

  /** @brief Reads the superblock; once, before anything else. `invalid_argument` for what is no EROFS,
   * `unsupported_operation` for what is not supported (see the file comment). */
  [[nodiscard]] result<void> mount() noexcept {
    if (!disk_.usable() || disk_.size() < 1024 + 128) {
      return reloco::unexpected(error::invalid_argument);
    }
    array<std::byte, 128> raw{};
    RELOCO_RETURN_IF_ERROR(disk_.read(1024, raw));
    const span<const std::byte> b(raw);
    bits_ = std::to_integer<unsigned>(b[12]);
    if (u32(b, 0) != 0xE0F5E1E2U || bits_ < 9 || bits_ > 16) {
      return reloco::unexpected(error::invalid_argument);
    }
    root_ = u16(b, 14);
    size_ = std::uint64_t{u32(b, 36)} << bits_;
    inodes_ = std::uint64_t{u32(b, 40)} << bits_;
    packed_ = u64(b, 96);
    const std::uint32_t needs = u32(b, 80);
    const bool more_devices = u16(b, 86) != 0;
    const bool large_directories = b[90] != std::byte{0};
    if ((needs & ~known_features) != 0 || more_devices || large_directories) {
      return reloco::unexpected(error::unsupported_operation);
    }
    padded_ = (needs & 1U) != 0;
    if (size_ > disk_.size() || inodes_ >= size_) {
      return reloco::unexpected(error::invalid_argument); // cut off
    }
    RELOCO_ASSIGN_OR_RETURN(const node top, load(root_));
    if (top.type != file_type::directory) {
      return reloco::unexpected(error::invalid_argument);
    }
    return {};
  }

  [[nodiscard]] std::uint32_t block_size() const noexcept { return std::uint32_t{1} << bits_; }
  /** @brief How long the image is; what follows on the disk, such as a signature, does not belong to it. */
  [[nodiscard]] std::uint64_t size_bytes() const noexcept { return size_; }

private:
  // LZ4 with zeros in front, large pieces, chunks, a second format, ends behind the index, fragments, and names of
  // attributes, which nothing here reads.
  static constexpr std::uint32_t known_features = 0x7F;

  static std::uint16_t u16(span<const std::byte> b, std::size_t at) noexcept { return le_at<std::uint16_t>(b, at); }
  static std::uint32_t u32(span<const std::byte> b, std::size_t at) noexcept { return le_at<std::uint32_t>(b, at); }
  static std::uint64_t u64(span<const std::byte> b, std::size_t at) noexcept { return le_at<std::uint64_t>(b, at); }
  static std::uint64_t up_to(std::uint64_t at, std::uint64_t unit) noexcept {
    return reloco::saturating_next_multiple_of(at, unit);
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
    if (id > size_ / 32) {
      return reloco::unexpected(error::io_error);
    }
    const std::uint64_t at = inodes_ + id * 32;
    array<std::byte, 24> raw{};
    RELOCO_RETURN_IF_ERROR(read_disk(at, raw));
    const std::uint16_t format = u16(raw, 0);
    const bool extended = (format & 1U) != 0;
    const unsigned how = format >> 1U & 7U;
    const std::uint16_t attributes = u16(raw, 2);
    if ((format >> 4U) != 0 || how > 4) {
      return reloco::unexpected(error::unsupported_operation);
    }
    node n;
    n.size = extended ? u64(raw, 8) : u32(raw, 8);
    n.start = u32(raw, 16);
    n.how = static_cast<layout>(how);
    n.behind = at + (extended ? 64U : 32U) + (attributes != 0 ? 12U + 4U * (attributes - 1U) : 0U);
    switch (u16(raw, 4) & 0xF000U) {
    case 0x4000U:
      n.type = file_type::directory;
      break;
    case 0x8000U:
      n.type = file_type::regular;
      break;
    case 0xA000U:
      n.type = file_type::symlink;
      break;
    default:
      return n;
    }
    if ((n.how == layout::packed_full || n.how == layout::packed_compact) && n.size != 0) {
      RELOCO_RETURN_IF_ERROR(load_packed(n));
    }
    return n;
  }
  /** @brief What is in front of the index of a compressed file. */
  [[nodiscard]] RELOCO_NOINLINE result<void> load_packed(node &n) noexcept {
    array<std::byte, 8> head{};
    RELOCO_RETURN_IF_ERROR(read_disk(up_to(n.behind, 8), head));
    const auto bits = std::to_integer<unsigned>(head[7]);
    if ((bits & 0x80U) != 0) {
      n.in_packed = true;
      n.tail = u64(head, 0) & ~(std::uint64_t{1} << 63U);
      return {};
    }
    n.advise = u16(head, 4);
    n.codecs = std::to_integer<std::uint8_t>(head[6]);
    n.cluster_bits = static_cast<std::uint8_t>(bits_ + (bits & 15U));
    const bool compact = n.how == layout::packed_compact;
    if (!compact && (n.advise & advise_extents) != 0) {
      return reloco::unexpected(error::unsupported_operation);
    }
    if (n.cluster_bits > (compact ? 14 : 16)) {
      return reloco::unexpected(error::unsupported_operation);
    }
    if ((n.advise & advise_fragment) != 0) {
      n.tail = u32(head, 0);
    } else if ((n.advise & advise_inline) != 0) {
      n.tail = u16(head, 2);
    }
    return {};
  }

  [[nodiscard]] result<std::size_t> read_link(node &n, span<char> out) noexcept {
    array<std::byte, 64> part{};
    for (std::size_t done = 0; done < out.size();) {
      const span<std::byte> now = part.as_span().first(std::min(part.size(), out.size() - done));
      RELOCO_RETURN_IF_ERROR(read(n, done, now));
      for (const std::byte b : now) {
        out[done++] = std::to_integer<char>(b);
      }
    }
    return out.size();
  }

  [[nodiscard]] RELOCO_NOINLINE result<optional<std::uint64_t>> next(node &dir, cursor &at, dir_entry &out) noexcept {
    for (;;) {
      if (at.block >= dir.size) {
        return optional<std::uint64_t>();
      }
      const std::uint64_t size = std::min<std::uint64_t>(block_size(), dir.size - at.block);
      array<std::byte, 12> raw{};
      if (size < raw.size()) {
        return reloco::unexpected(error::io_error);
      }
      RELOCO_RETURN_IF_ERROR(read(dir, at.block, raw)); // the first says where the names begin
      const std::uint32_t names = u16(raw, 8);
      if (names < raw.size() || names % raw.size() != 0 || names > size) {
        return reloco::unexpected(error::io_error);
      }
      if (at.index == names / raw.size()) {
        at.index = 0;
        at.block += block_size();
        continue;
      }
      RELOCO_RETURN_IF_ERROR(read(dir, at.block + at.index * raw.size(), raw));
      const std::uint32_t from = u16(raw, 8);
      const std::uint64_t id = u64(raw, 0);
      const auto type = std::to_integer<unsigned>(raw[10]);
      std::uint64_t to = size;
      ++at.index;
      if (at.index != names / raw.size()) {
        RELOCO_RETURN_IF_ERROR(read(dir, at.block + at.index * raw.size(), raw));
        to = u16(raw, 8);
      }
      if (from < names || to <= from || to > size) {
        return reloco::unexpected(error::io_error);
      }
      const auto room = static_cast<std::size_t>(std::min<std::uint64_t>(max_name_length, to - from));
      RELOCO_RETURN_IF_ERROR(read(dir, at.block + from, name_room(out, room)));
      std::size_t length = 0;
      while (length < room && out.name[length] != '\0') { // the last one of a block ends with zeros
        ++length;
      }
      out.name_length = static_cast<std::uint8_t>(length);
      if (length == 0 || out.name_view() == "." || out.name_view() == "..") {
        continue;
      }
      out.type = type == 1   ? file_type::regular
                 : type == 2 ? file_type::directory
                 : type == 7 ? file_type::symlink
                             : file_type::other;
      return optional<std::uint64_t>(id);
    }
  }

  [[nodiscard]] result<std::size_t> read(const node &n, std::uint64_t at, span<std::byte> out) noexcept {
    if (at > n.size || out.size() > n.size - at) {
      return reloco::unexpected(error::io_error);
    }
    if (n.how == layout::packed_full || n.how == layout::packed_compact) {
      RELOCO_RETURN_IF_ERROR(read_packed(n, at, out));
      return out.size();
    }
    std::size_t done = 0;
    while (done < out.size()) {
      RELOCO_ASSIGN_OR_RETURN(const run r, find_run(n, at + done));
      const span<std::byte> to =
          out.subspan(done, static_cast<std::size_t>(std::min<std::uint64_t>(r.size, out.size() - done)));
      if (r.hole) {
        to.fill(std::byte{0});
      } else {
        RELOCO_RETURN_IF_ERROR(read_disk(r.at, to));
      }
      done += to.size();
    }
    return done;
  }

  // Files that are not compressed.

  struct run {
    std::uint64_t at{0};
    std::uint64_t size{0};
    bool hole{false};
  };
  [[nodiscard]] RELOCO_NOINLINE result<run> find_run(const node &n, std::uint64_t at) noexcept {
    constexpr std::uint32_t nowhere = 0xFFFFFFFFU;
    if (n.how == layout::chunks) {
      const unsigned bits = bits_ + (n.start & 31U);
      const bool long_index = (n.start & 32U) != 0;
      if ((n.start & 0xFFC0U) != 0) {
        return reloco::unexpected(error::unsupported_operation);
      }
      const std::uint64_t within = at & ((std::uint64_t{1} << bits) - 1);
      const std::size_t unit = long_index ? 8 : 4;
      array<std::byte, 8> raw{};
      RELOCO_RETURN_IF_ERROR(read_disk(up_to(n.behind, unit) + (at >> bits) * unit, raw.as_span().first(unit)));
      const std::uint32_t block = u32(raw, long_index ? 4 : 0);
      if (block != nowhere && long_index && u16(raw, 2) != 0) {
        return reloco::unexpected(error::unsupported_operation); // on another device
      }
      return run{(std::uint64_t{block} << bits_) + within, (std::uint64_t{1} << bits) - within, block == nowhere};
    }
    if (n.how == layout::inlined) {
      const std::uint64_t end = (n.size - 1) >> bits_ << bits_; // the last block is behind the inode
      if (at >= end) {
        return run{n.behind + (at - end), n.size - at, false};
      }
      return run{(std::uint64_t{n.start} << bits_) + at, end - at, n.start == nowhere};
    }
    return run{(std::uint64_t{n.start} << bits_) + at, n.size - at, n.start == nowhere};
  }

  // Compressed files.

  [[nodiscard]] static std::uint64_t clusters_of(const node &n) noexcept {
    return ((n.size - 1) >> n.cluster_bits) + 1;
  }

  /** @brief Where the compact index has the entry of a cluster. */
  struct compact_place {
    std::uint64_t pack{0}; // several entries, and a block number behind them
    std::size_t entries{0};
    std::size_t pack_size{0};
    std::size_t index{0};
  };
  [[nodiscard]] static compact_place find_compact(const node &n, std::uint64_t index) noexcept {
    // Entries of 4 bytes up to the next multiple of 32, then of 2 bytes as long as 16 fill a pack, then of 4 again.
    const std::uint64_t base = up_to(n.behind, 8) + 8;
    const std::uint64_t total = clusters_of(n);
    const std::uint64_t first = (32 - base % 32) % 32 / 4;
    const bool dense = (n.advise & advise_compact_2b) != 0 && first < total;
    const std::uint64_t middle = dense ? (total - first) / 16 * 16 : 0;
    std::uint64_t at = base;
    std::size_t entries = 2;
    std::size_t size = 4;
    if (index >= first) {
      at += first * 4;
      index -= first;
      if (index < middle) {
        entries = 16;
        size = 2;
      } else {
        at += middle * 2;
        index -= middle;
      }
    }
    at += index * size;
    const std::uint64_t pack = at / (entries * size) * (entries * size);
    return {pack, entries, entries * size, static_cast<std::size_t>((at - pack) / size)};
  }

  /** @brief One entry of a pack: a type, and a number of @p low bits. */
  struct bits_of {
    cluster::kind type;
    std::uint32_t low;
  };
  [[nodiscard]] static bits_of entry_of(span<const std::byte> pack, const compact_place &p, unsigned low,
                                        std::size_t index) noexcept {
    const std::size_t width = (p.pack_size - 4) * 8 / p.entries;
    const std::size_t bit = width * index;
    std::uint32_t word = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      word |= std::to_integer<std::uint32_t>(pack[bit / 8 + i]) << (8U * i); // the block number is behind the last one
    }
    word >>= bit % 8;
    return {static_cast<cluster::kind>(word >> low & 3U), word & ((1U << low) - 1U)};
  }

  [[nodiscard]] result<cluster> load_cluster(const node &n, std::uint64_t index) noexcept {
    if (index >= clusters_of(n)) {
      return reloco::unexpected(error::io_error);
    }
    if (n.how == layout::packed_full) {
      return load_full(n, index);
    }
    return load_compact(n, index);
  }
  static constexpr std::uint32_t has_blocks = 1U << 11U; // instead of the way back

  [[nodiscard]] RELOCO_NOINLINE result<cluster> load_full(const node &n, std::uint64_t index) noexcept {
    array<std::byte, 8> raw{};
    RELOCO_RETURN_IF_ERROR(read_disk(up_to(n.behind, 8) + 16 + index * 8, raw));
    cluster c;
    const std::uint16_t advise = u16(raw, 0);
    c.type = static_cast<cluster::kind>(advise & 3U);
    if (c.type == cluster::behind) {
      const std::uint16_t back = u16(raw, 4);
      const bool blocks = (back & has_blocks) != 0;
      c.back = blocks ? 1U : back;
      c.blocks = blocks ? back & (has_blocks - 1U) : 0U;
      return c;
    }
    c.partial = (advise & 0x8000U) != 0;
    c.offset = u16(raw, 2);
    c.block = u32(raw, 4);
    if (c.offset >= std::uint32_t{1} << n.cluster_bits) {
      return reloco::unexpected(error::io_error);
    }
    return c;
  }

  [[nodiscard]] RELOCO_NOINLINE result<cluster> load_compact(const node &n, std::uint64_t index) noexcept {
    const compact_place p = find_compact(n, index);
    if (p.entries == 16 && n.cluster_bits > 12) {
      return reloco::unexpected(error::io_error);
    }
    array<std::byte, 32> room{};
    const span<std::byte> pack = room.as_span().first(p.pack_size);
    RELOCO_RETURN_IF_ERROR(read_disk(p.pack, pack));
    const unsigned low = std::max<unsigned>(n.cluster_bits, 12);
    const bits_of e = entry_of(pack, p, low, p.index);
    cluster c;
    c.type = e.type;
    if (c.type == cluster::behind) {
      if ((e.low & has_blocks) != 0) {
        c.back = 1;
        c.blocks = e.low & (has_blocks - 1U);
      } else if (p.index + 1 != p.entries) {
        c.back = e.low;
      } else { // the last one says how far it is to the next head, so this comes from the one before
        const bits_of before = entry_of(pack, p, low, p.index - 1);
        c.back = 1;
        if (before.type == cluster::behind) {
          c.back += (before.low & has_blocks) != 0 ? 1U : before.low;
        }
      }
      return c;
    }
    c.offset = e.low;
    if (c.offset >= std::uint32_t{1} << n.cluster_bits) {
      return reloco::unexpected(error::io_error);
    }
    // The block is that of the pack, and what the pieces before this one in the pack take.
    const bool big = (n.advise & (advise_big1 | advise_big2)) != 0;
    std::uint32_t blocks = big ? 0 : 1;
    std::size_t i = p.index;
    while (i > 0) {
      const bits_of before = entry_of(pack, p, low, --i);
      if (before.type != cluster::behind) {
        ++blocks;
        continue;
      }
      if (!big) {
        if (before.low > i) {
          break; // its head is in the pack before
        }
        i -= before.low;
        ++blocks;
        continue;
      }
      if ((before.low & has_blocks) != 0) {
        blocks += before.low & (has_blocks - 1U);
        i -= i != 0 ? 1U : 0U; // its head
        continue;
      }
      if (before.low <= 1) {
        return reloco::unexpected(error::io_error);
      }
      i -= std::min<std::size_t>(i, before.low - 2); // to the one that has the number of blocks
    }
    c.block = u32(pack, p.pack_size - 4) + blocks;
    return c;
  }

  /** @brief The piece that has the byte @p at. */
  [[nodiscard]] RELOCO_NOINLINE result<extent> find_extent(const node &n, std::uint64_t at) noexcept {
    if (n.in_packed) {
      extent e;
      e.size = n.size;
      e.packed_at = n.tail;
      e.fragment = true;
      return e;
    }
    const unsigned bits = n.cluster_bits;
    const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
    const std::uint64_t here = at >> bits;
    std::uint64_t head = here;
    std::uint64_t end = n.size;
    bool ends_here = false;
    RELOCO_ASSIGN_OR_RETURN(cluster c, load_cluster(n, here));
    if (c.type != cluster::behind && (at & mask) < c.offset) { // the piece before ends in this cluster
      end = (here << bits) + c.offset;
      ends_here = true;
      c.type = cluster::behind;
      c.back = 1;
    }
    while (c.type == cluster::behind) {
      if (c.back == 0 || c.back > head) {
        return reloco::unexpected(error::io_error);
      }
      head -= c.back;
      RELOCO_ASSIGN_OR_RETURN(c, load_cluster(n, head));
    }
    const std::uint64_t total = clusters_of(n);
    for (std::uint64_t i = here + 1; !ends_here && i < total; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const cluster next, load_cluster(n, i));
      if (next.type != cluster::behind) {
        end = (i << bits) + next.offset;
        ends_here = true;
      }
    }
    extent e;
    e.at = (head << bits) + c.offset;
    if (e.at > at || end <= at || end > n.size) {
      return reloco::unexpected(error::io_error);
    }
    e.size = end - e.at;
    e.type = c.type;
    e.partial = c.partial;
    if (end == n.size && !fill_tail(n, c, e)) {
      return e;
    }
    e.packed_at = std::uint64_t{c.block} << bits_;
    RELOCO_ASSIGN_OR_RETURN(e.packed_size, packed_size(n, c, head));
    return e;
  }
  /** @brief The last piece may be somewhere else: false if it is. */
  [[nodiscard]] static bool fill_tail(const node &n, const cluster &c, extent &e) noexcept {
    if ((n.advise & advise_fragment) != 0) {
      e.fragment = true;
      e.packed_at = n.tail | (n.how == layout::packed_full ? std::uint64_t{c.block} << 32U : 0U);
      return false;
    }
    if ((n.advise & advise_inline) != 0 && n.tail != 0) {
      if (n.how == layout::packed_full) {
        e.packed_at = up_to(n.behind, 8) + 16 + clusters_of(n) * 8;
      } else {
        const compact_place last = find_compact(n, clusters_of(n) - 1);
        e.packed_at = last.pack + last.pack_size;
      }
      e.packed_size = static_cast<std::size_t>(n.tail);
      return false;
    }
    return true;
  }
  [[nodiscard]] result<std::size_t> packed_size(const node &n, const cluster &c, std::uint64_t head) noexcept {
    const std::size_t one = std::size_t{1} << n.cluster_bits;
    const bool big = (c.type == cluster::head1 && (n.advise & advise_big1) != 0) ||
                     (c.type == cluster::head2 && (n.advise & advise_big2) != 0);
    if (!big || reloco::saturating_sum(head, 1U) >= clusters_of(n)) {
      return one;
    }
    RELOCO_ASSIGN_OR_RETURN(const cluster next, load_cluster(n, head + 1));
    if (next.type != cluster::behind) {
      return one;
    }
    if (next.back != 1 || next.blocks == 0) {
      return reloco::unexpected(error::io_error);
    }
    return std::size_t{next.blocks} << bits_;
  }

  [[nodiscard]] RELOCO_NOINLINE result<void> read_packed(node n, std::uint64_t at, span<std::byte> out) noexcept {
    bool in_fragments = false;
    while (!out.empty()) {
      if (!in_fragments || n.how == layout::packed_full || n.how == layout::packed_compact) {
        RELOCO_ASSIGN_OR_RETURN(const extent e, find_extent(n, at));
        const std::uint64_t from = at - e.at;
        if (e.fragment) { // this is the end of the file: go on in the inode that has the ends of many
          if (in_fragments || packed_ == 0) {
            return reloco::unexpected(error::io_error);
          }
          in_fragments = true;
          at = e.packed_at + from;
          RELOCO_ASSIGN_OR_RETURN(n, load(packed_));
          if (at > n.size || out.size() > n.size - at) {
            return reloco::unexpected(error::io_error);
          }
          continue;
        }
        const span<std::byte> to =
            out.first(static_cast<std::size_t>(std::min<std::uint64_t>(e.size - from, out.size())));
        RELOCO_RETURN_IF_ERROR(read_extent(n, e, from, to));
        at += to.size();
        out = out.subspan(to.size());
        continue;
      }
      RELOCO_ASSIGN_OR_RETURN(const run r, find_run(n, at)); // fragments that are not compressed
      const span<std::byte> to = out.first(static_cast<std::size_t>(std::min<std::uint64_t>(r.size, out.size())));
      if (r.hole) {
        to.fill(std::byte{0});
      } else {
        RELOCO_RETURN_IF_ERROR(read_disk(r.at, to));
      }
      at += to.size();
      out = out.subspan(to.size());
    }
    return {};
  }

  [[nodiscard]] RELOCO_NOINLINE result<void> read_extent(const node &n, const extent &e, std::uint64_t from,
                                                         span<std::byte> out) noexcept {
    if (e.type == cluster::raw) {
      if (e.size > e.packed_size) {
        return reloco::unexpected(error::io_error);
      }
      if ((n.advise & advise_interlaced) == 0) {
        return read_disk(e.packed_at + from, out);
      }
      // Each byte is where it would be in a block of its own, so the end of the piece may be at the start of it.
      const std::uint64_t place = ((e.at & (block_size() - 1)) + from) % block_size();
      const span<std::byte> first =
          out.first(static_cast<std::size_t>(std::min<std::uint64_t>(block_size() - place, out.size())));
      RELOCO_RETURN_IF_ERROR(read_disk(e.packed_at + place, first));
      return read_disk(e.packed_at, out.subspan(first.size()));
    }
    const unsigned codec = e.type == cluster::head1 ? n.codecs & 15U : n.codecs >> 4U;
    if (out.size() == e.size && !e.partial) {
      RELOCO_ASSIGN_OR_RETURN(const std::size_t got, unpack_extent(e, codec, out));
      if (got != out.size()) {
        return reloco::unexpected(error::io_error);
      }
      return {};
    }
    if (held_ != e.packed_at) {
      if (e.size > room_.plain.size()) {
        return reloco::unexpected(error::capacity_exceeded);
      }
      if (e.partial && codec == 1) {
        return reloco::unexpected(error::unsupported_operation); // nothing says how long all of it is
      }
      held_.reset();
      const auto size = static_cast<std::size_t>(e.size);
      RELOCO_ASSIGN_OR_RETURN(held_size_, unpack_extent(e, codec, e.partial ? room_.plain : room_.plain.first(size)));
      if (e.partial ? held_size_ < size : held_size_ != size) {
        return reloco::unexpected(error::io_error);
      }
      held_ = e.packed_at;
    }
    if (from > held_size_ || out.size() > held_size_ - from) {
      return reloco::unexpected(error::io_error);
    }
    out.copy_from(room_.plain.subspan(static_cast<std::size_t>(from), out.size()));
    return {};
  }
  /** @brief Unpacks all that is packed with @p e: how much that is. */
  [[nodiscard]] RELOCO_NOINLINE result<std::size_t> unpack_extent(const extent &e, unsigned codec,
                                                                  span<std::byte> out) noexcept {
    constexpr std::size_t front = erofs_packed_extra;
    if (room_.packed.size() < front || room_.packed.size() - front < e.packed_size) {
      return reloco::unexpected(error::capacity_exceeded);
    }
    const span<std::byte> all = room_.packed.first(front + e.packed_size);
    RELOCO_RETURN_IF_ERROR(read_disk(e.packed_at, all.subspan(front)));
    std::size_t begin = front; // there are zeros in front of it
    while (begin < all.size() && all[begin] == std::byte{0}) {
      ++begin;
    }
    if (begin == all.size()) {
      return reloco::unexpected(error::io_error);
    }
    result<std::size_t> got = reloco::unexpected(error::unsupported_operation);
    switch (codec) {
    case 0:
      if (padded_) {
        got = unpack_(block_codec::lz4, all.subspan(begin), out);
      }
      break;
    case 1: {
      // The first byte, which is always 0 in LZMA, has the properties instead, inverted: make an .lzma file of it.
      const span<std::byte> file = all.subspan(begin - front);
      file[0] = ~file[front];
      file[front] = std::byte{0};
      const std::uint64_t size = out.size();
      for (std::size_t i = 0; i < 4; ++i) {
        file[1 + i] = std::byte{i == 3 ? std::uint8_t{1} : std::uint8_t{0}}; // 16 MiB: matches go as far as they like
      }
      for (std::size_t i = 0; i < 8; ++i) {
        file[5 + i] = static_cast<std::byte>(size >> (8U * i) & 0xFFU);
      }
      got = unpack_(block_codec::lzma, file, out);
      break;
    }
    case 2:
      got = unpack_(block_codec::deflate, all.subspan(begin), out);
      break;
    case 3:
      got = unpack_(block_codec::zstd, all.subspan(begin), out);
      break;
    default:
      break;
    }
    return got;
  }

  byte_source disk_;
  compressed_room room_;
  decompress_ref unpack_;
  unsigned bits_{12};
  bool padded_{false};
  std::uint64_t root_{0};
  std::uint64_t size_{0};
  std::uint64_t inodes_{0};
  std::uint64_t packed_{0};
  optional<std::uint64_t> held_{}; // what is in `plain`
  std::size_t held_size_{0};
};

} // namespace detail::ero

/** @brief An EROFS image on a disk; see the file comment. */
class RELOCO_POINTER erofs_filesystem : public detail::tree_filesystem<detail::ero::reader> {
public:
  /** @brief All of these have to outlive it, as has the disk. */
  erofs_filesystem(hw::block_device_ref dev RELOCO_LIFETIMEBOUND, compressed_room room RELOCO_LIFETIMEBOUND,
                   decompress_ref unpack RELOCO_LIFETIMEBOUND) noexcept
      : tree_filesystem(detail::ero::reader(dev, room, unpack)) {}

  /** @brief Reads the superblock; once, before anything else. `invalid_argument` for what is no EROFS,
   * `unsupported_operation` for what is not supported (see the file comment). */
  [[nodiscard]] reloco::result<void> mount() noexcept { return reader_.mount(); }
  [[nodiscard]] std::uint32_t block_size() const noexcept { return reader_.block_size(); }
  /** @brief How long the image is; what follows on the disk, such as a signature, does not belong to it. */
  [[nodiscard]] std::uint64_t size_bytes() const noexcept { return reader_.size_bytes(); }
};

template <> struct filesystem_traits<erofs_filesystem> : detail::tree_traits<erofs_filesystem> {
  static reloco::result<filesystem_info> try_statfs(erofs_filesystem &f) noexcept {
    return filesystem_info{f.block_size(), (f.size_bytes() + f.block_size() - 1) / f.block_size(), 0};
  }
};

} // namespace structo::fs
