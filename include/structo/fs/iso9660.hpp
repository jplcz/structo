// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file iso9660.hpp
 * @brief `structo::fs::iso9660_filesystem`: reads ISO 9660, the filesystem of CDs, DVDs and their images, through
 * `filesystem_ref`, and says what a computer starts from such a disk (El Torito). Nothing is allocated.
 *
 * @code
 * static reloco::array<std::byte, 2048> block;                            // a block of the disk
 * structo::fs::iso9660_filesystem cd(drive, block);                       // a drive, or a file with an image
 * if (auto ok = cd.mount(); !ok) ...
 * structo::fs::filesystem_ref fs(cd);
 * auto size = fs.try_read_file("/boot/vmlinuz", kernel);
 *
 * for (std::size_t i = 0;; ++i) {                                         // what a BIOS or UEFI may start
 *   auto image = cd.boot_image(i);
 *   if (!image || !image->has_value()) break;
 *   if ((*image)->platform == structo::fs::iso_platform::efi) ...         // a FAT filesystem at (*image)->offset
 * }
 * @endcode
 *
 * - Names are those of Rock Ridge if the disk has them, else those of Joliet, else those of ISO 9660, in lower case and
 *   without their version, as Linux shows them: `README.TXT;1` is `readme.txt`. `names()` says which.
 * - Symbolic links are followed, and directories that Rock Ridge has moved are where they belong. Owners, permissions
 *   and times are not shown.
 * - Files may have several parts, so be larger than 4 GiB. Not read are files that are interleaved, or packed with
 *   zisofs: `unsupported_operation`. Of several sessions, only the first is seen.
 * - UDF, which most video DVDs and Windows' installation disks have, is something else; many have both.
 * - Damage gives an error, never anything outside of the buffers, but nothing here notices changes.
 */

#include <structo/fs/detail/tree_filesystem.hpp>
#include <structo/fs/filesystem_ref.hpp>
#include <structo/hw/block_device_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::fs {

/** @brief Where the names of an ISO 9660 filesystem are from. */
enum class iso_names : std::uint8_t {
  plain,      ///< ISO 9660: `readme.txt`; often at most 8 and 3 characters.
  joliet,     ///< Microsoft's: Unicode, up to 64 characters or a few more.
  rock_ridge, ///< Unix': any bytes, also symbolic links.
};

/** @brief What a boot image is for. */
enum class iso_platform : std::uint8_t { bios = 0, power_pc = 1, mac = 2, efi = 0xEF };

/** @brief Something that a computer can start from a CD. */
struct iso_boot_image {
  iso_platform platform{iso_platform::bios};
  bool bootable{false};
  /** @brief 0 for an image that is started as it is, as nearly all are now; 1 to 3 for one of a floppy disk with 1.2,
   * 1.44 or 2.88 MB, 4 for one of a hard disk. */
  std::uint8_t media{0};
  /** @brief For a BIOS: where in memory it wants to be, divided by 16. 0 stands for 0x7C0. */
  std::uint16_t load_segment{0};
  /** @brief How much a BIOS loads. For `efi` it is often 0 or 1: the filesystem at `offset` knows its own size. */
  std::uint32_t load_bytes{0};
  std::uint64_t offset{0}; ///< Where it begins on the disk, in bytes.
};

namespace detail::iso {

inline constexpr std::size_t sector = 2048;

struct extent {
  std::uint64_t start{0}; // on the disk, in bytes
  std::uint64_t size{0};
  std::uint64_t base{0};   // where in the file it begins
  std::uint64_t record{0}; // the directory record that has it
};
struct node {
  file_type type{file_type::other};
  std::uint64_t size{0};
  bool strange{false}; // interleaved or packed: not read here
  extent first{};
  extent now{}; // files: the part of the last read
};
struct cursor {
  std::uint64_t at{0}; // in the directory
  bool inside{false};  // the last record was not the last part of its file
};
/** @brief The fixed part of a directory record. */
struct record {
  std::size_t length{0};
  std::size_t name_length{0};
  std::uint8_t flags{0};
  bool interleaved{false};
  extent data{};
};
inline constexpr std::uint8_t is_directory = 2;
inline constexpr std::uint8_t is_associated = 4;
inline constexpr std::uint8_t has_more = 0x80;

/** @brief A walk through the system use entries of a record, which may go on somewhere else. */
struct entries {
  std::uint64_t at{0};
  std::uint64_t left{0};
  std::uint64_t next_at{0};
  std::uint64_t next_left{0};
  unsigned jumps{0};
  bool damaged{false}; // which looks like the end
  // Of the entry found last:
  std::uint16_t what{0};
  std::uint64_t data{0};
  std::size_t size{0};
};
[[nodiscard]] constexpr std::uint16_t name_of(char a, char b) noexcept {
  return static_cast<std::uint16_t>(static_cast<unsigned char>(a) | static_cast<unsigned char>(b) << 8U);
}

/** @brief What Rock Ridge says about a record. */
struct extras {
  file_type type{file_type::other};
  bool typed{false};
  bool named{false};
  bool moved{false};       // shown only where it belongs
  bool packed{false};      // zisofs
  std::uint64_t child{0};  // the directory that belongs here, in bytes
  std::uint64_t target{0}; // the length of the target of a link
};

/** @brief Puts a text together from parts, or only counts, if there is no room. */
class RELOCO_POINTER joiner {
public:
  explicit joiner(span<char> out RELOCO_LIFETIMEBOUND) noexcept : out_(out) {}
  void add(span<const std::byte> part) noexcept {
    for (const std::byte b : part) {
      add(std::to_integer<char>(b));
    }
  }
  void add(char c) noexcept {
    if (size_ < out_.size()) {
      out_[size_] = c;
    }
    ++size_;
  }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
  span<char> out_;
  std::size_t size_{0};
};

class RELOCO_POINTER reader {
public:
  using node = iso::node;
  using cursor = iso::cursor;

  /** @brief Both have to outlive it, as has the disk. */
  reader(hw::block_device_ref dev RELOCO_LIFETIMEBOUND, span<std::byte> block RELOCO_LIFETIMEBOUND) noexcept
      : disk_(dev, block) {}

  [[nodiscard]] RELOCO_NOINLINE result<void> mount() noexcept {
    if (!disk_.usable()) {
      return reloco::unexpected(error::invalid_argument);
    }
    optional<std::uint64_t> plain;
    optional<std::uint64_t> joliet;
    RELOCO_RETURN_IF_ERROR(read_volumes(plain, joliet));
    if (!plain) {
      return reloco::unexpected(error::invalid_argument);
    }
    root_ = *plain;
    RELOCO_RETURN_IF_ERROR(find_rock_ridge());
    if (names_ == iso_names::plain && joliet) {
      root_ = *joliet;
      names_ = iso_names::joliet;
    }
    RELOCO_ASSIGN_OR_RETURN(const node top, load(root_));
    if (top.type != file_type::directory) {
      return reloco::unexpected(error::invalid_argument);
    }
    return {};
  }
  [[nodiscard]] iso_names names() const noexcept { return names_; }
  [[nodiscard]] std::uint32_t block_size() const noexcept { return block_size_; }
  [[nodiscard]] std::uint64_t blocks() const noexcept { return blocks_; }
  [[nodiscard]] string_view label() const noexcept RELOCO_LIFETIMEBOUND {
    return string_view(label_.as_span().first(label_size_));
  }

  [[nodiscard]] result<optional<iso_boot_image>> boot_image(std::size_t index) noexcept {
    if (catalog_ == 0) {
      return optional<iso_boot_image>();
    }
    array<std::byte, 32> raw{};
    RELOCO_RETURN_IF_ERROR(disk_.read(catalog_, raw));
    unsigned sum = 0;
    for (std::size_t i = 0; i < raw.size(); i += 2) {
      sum += le_at<std::uint16_t>(raw, i);
    }
    if (raw[0] != std::byte{1} || raw[30] != std::byte{0x55} || raw[31] != std::byte{0xAA} || (sum & 0xFFFFU) != 0) {
      return reloco::unexpected(error::bad_message);
    }
    auto platform = static_cast<iso_platform>(raw[1]);
    std::uint64_t at = catalog_ + raw.size();
    // The first one has no header. After it come sections, each with a header that counts its images.
    unsigned left = 1;
    bool last = false;
    std::size_t found = 0;
    for (unsigned i = 0; i < 1024; ++i, at += raw.size()) {
      if (left == 0 && last) {
        return optional<iso_boot_image>();
      }
      RELOCO_RETURN_IF_ERROR(disk_.read(at, raw));
      const auto kind = std::to_integer<unsigned>(raw[0]);
      if (left == 0 && (kind == 0x90 || kind == 0x91)) {
        last = kind == 0x91;
        platform = static_cast<iso_platform>(raw[1]);
        left = le_at<std::uint16_t>(raw, 2);
        continue;
      }
      if (kind == 0x44) {
        continue; // more about the last one
      }
      if (left == 0) {
        return optional<iso_boot_image>(); // there are no sections
      }
      if (kind != 0x88 && kind != 0) {
        return reloco::unexpected(error::bad_message);
      }
      --left;
      if (found++ != index) {
        continue;
      }
      iso_boot_image image;
      image.platform = platform;
      image.bootable = kind == 0x88;
      image.media = std::to_integer<std::uint8_t>(raw[1] & std::byte{0x0F});
      image.load_segment = le_at<std::uint16_t>(raw, 2);
      image.load_bytes = std::uint32_t{le_at<std::uint16_t>(raw, 6)} * 512;
      image.offset = std::uint64_t{le_at<std::uint32_t>(raw, 8)} * sector;
      return optional<iso_boot_image>(image);
    }
    return reloco::unexpected(error::bad_message);
  }

  // What tree_filesystem needs. The number of a file or directory is where its record is.

  [[nodiscard]] std::uint64_t root() const noexcept { return root_; }

  [[nodiscard]] RELOCO_NOINLINE result<node> load(std::uint64_t id) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const record r, read_record(id));
    node n;
    n.type = (r.flags & is_directory) != 0 ? file_type::directory : file_type::regular;
    n.first = r.data;
    n.now = r.data;
    n.size = r.data.size;
    n.strange = r.interleaved;
    if (names_ == iso_names::rock_ridge) {
      RELOCO_ASSIGN_OR_RETURN(const extras x, look(id, r, nullopt));
      n.type = x.typed ? x.type : n.type;
      n.strange = n.strange || x.packed;
      if (n.type == file_type::symlink) {
        n.size = x.target;
        return n;
      }
    }
    if ((r.flags & has_more) != 0) {
      RELOCO_ASSIGN_OR_RETURN(n.size, size_of_all(r.data));
    }
    return n;
  }

  [[nodiscard]] result<std::size_t> read_link(node &n, span<char> out) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const record r, read_record(n.first.record));
    joiner target(out);
    RELOCO_RETURN_IF_ERROR(join_target(entries_of(n.first.record, r), target));
    if (target.size() > out.size()) {
      return reloco::unexpected(error::capacity_exceeded);
    }
    return target.size();
  }

  [[nodiscard]] RELOCO_NOINLINE result<optional<std::uint64_t>> next(node &dir, cursor &at, dir_entry &out) noexcept {
    while (at.at < dir.size) {
      const std::uint64_t id = dir.first.start + at.at;
      array<std::byte, 1> length{};
      RELOCO_RETURN_IF_ERROR(disk_.read(id, length));
      if (length[0] == std::byte{0}) { // the rest of the sector is empty
        at.at += sector - at.at % sector;
        continue;
      }
      RELOCO_ASSIGN_OR_RETURN(const record r, read_record(id));
      at.at += r.length;
      const bool inside = at.inside;
      at.inside = (r.flags & has_more) != 0;
      if (inside || (r.flags & is_associated) != 0) {
        continue;
      }
      RELOCO_ASSIGN_OR_RETURN(const optional<std::uint64_t> found, describe(id, r, out));
      if (found) {
        return found;
      }
    }
    return optional<std::uint64_t>();
  }

  [[nodiscard]] RELOCO_NOINLINE result<std::size_t> read(node &n, std::uint64_t at, span<std::byte> out) noexcept {
    if (n.strange) {
      return reloco::unexpected(error::unsupported_operation);
    }
    if (at < n.now.base) {
      n.now = n.first;
    }
    std::size_t done = 0;
    while (done < out.size()) {
      const std::uint64_t within = reloco::saturating_sum(at, done) - n.now.base;
      if (within >= n.now.size) {
        RELOCO_ASSIGN_OR_RETURN(n.now, next_part(n.now));
        continue;
      }
      const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(out.size() - done, n.now.size - within));
      RELOCO_RETURN_IF_ERROR(disk_.read(n.now.start + within, out.subspan(done, size)));
      done += size;
    }
    return done;
  }

private:
  /** @brief Finds the root directories, and the list of what can be started. */
  [[nodiscard]] RELOCO_NOINLINE result<void> read_volumes(optional<std::uint64_t> &plain,
                                                          optional<std::uint64_t> &joliet) noexcept {
    for (std::uint64_t at = 16 * sector;; at += sector) {
      array<std::byte, 192> raw{};
      if (at > 100 * sector || disk_.size() < at + sector) {
        break;
      }
      RELOCO_RETURN_IF_ERROR(disk_.read(at, raw));
      if (string_view::from_bytes(raw.as_span().subspan(1, 5)) != "CD001") {
        break; // some have no terminator
      }
      const auto type = std::to_integer<unsigned>(raw[0]);
      if (type == 255) {
        break;
      }
      if (type == 0 && string_view::from_bytes(raw.as_span().subspan(7, 23)) == "EL TORITO SPECIFICATION") {
        catalog_ = std::uint64_t{le_at<std::uint32_t>(raw, 71)} * sector;
      } else if (type == 1 && !plain) {
        RELOCO_RETURN_IF_ERROR(take_volume(raw));
        plain = root_of(raw);
      } else if (type == 2 && !joliet && raw[88] == std::byte{'%'} && raw[89] == std::byte{'/'} &&
                 (raw[90] == std::byte{'@'} || raw[90] == std::byte{'C'} || raw[90] == std::byte{'E'})) {
        joliet = root_of(raw);
      }
    }
    return {};
  }
  /** @brief From a volume descriptor. */
  [[nodiscard]] result<void> take_volume(span<const std::byte> raw) noexcept {
    block_size_ = le_at<std::uint16_t>(raw, 128);
    blocks_ = le_at<std::uint32_t>(raw, 80);
    if (block_size_ != 512 && block_size_ != 1024 && block_size_ != 2048) {
      return reloco::unexpected(error::invalid_argument);
    }
    label_size_ = 0;
    for (std::size_t i = 0; i < label_.size(); ++i) {
      label_[i] = std::to_integer<char>(raw[40 + i]);
      label_size_ = label_[i] != ' ' && label_[i] != '\0' ? i + 1 : label_size_;
    }
    return {};
  }
  /** @brief The record "." of the root directory, which says the same as the one in the volume descriptor. */
  [[nodiscard]] std::uint64_t root_of(span<const std::byte> raw) const noexcept {
    return (std::uint64_t{le_at<std::uint32_t>(raw, 158)} + std::to_integer<unsigned>(raw[157])) * block_size_;
  }

  [[nodiscard]] RELOCO_NOINLINE result<record> read_record(std::uint64_t id) noexcept {
    array<std::byte, 33> raw{};
    RELOCO_RETURN_IF_ERROR(disk_.read(id, raw));
    record r;
    r.length = std::to_integer<std::size_t>(raw[0]);
    r.name_length = std::to_integer<std::size_t>(raw[32]);
    r.flags = std::to_integer<std::uint8_t>(raw[25]);
    r.interleaved = raw[26] != std::byte{0} || raw[27] != std::byte{0};
    if (r.name_length == 0 || r.length < reloco::saturating_sum(raw.size(), r.name_length) ||
        reloco::saturating_sum(id % sector, r.length) > sector) {
      return reloco::unexpected(error::io_error);
    }
    r.data.start = (std::uint64_t{le_at<std::uint32_t>(raw, 2)} + std::to_integer<unsigned>(raw[1])) * block_size_;
    r.data.size = le_at<std::uint32_t>(raw, 10);
    r.data.record = id;
    return r;
  }
  /** @brief The part of a file after @p part, which is in the next record of the directory. */
  [[nodiscard]] RELOCO_NOINLINE result<extent> next_part(const extent &part) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const record r, read_record(part.record));
    if ((r.flags & has_more) == 0) {
      return reloco::unexpected(error::io_error);
    }
    std::uint64_t at = part.record + r.length;
    array<std::byte, 1> length{};
    if (at % sector != 0) {
      RELOCO_RETURN_IF_ERROR(disk_.read(at, length));
      if (length[0] == std::byte{0}) {
        at += sector - at % sector;
      }
    }
    RELOCO_ASSIGN_OR_RETURN(const record other, read_record(at));
    extent out = other.data;
    out.base = part.base + part.size;
    return out;
  }
  [[nodiscard]] RELOCO_NOINLINE result<std::uint64_t> size_of_all(extent part) noexcept {
    for (unsigned i = 0; i < 4096; ++i) { // some 16 TiB
      RELOCO_ASSIGN_OR_RETURN(const record r, read_record(part.record));
      if ((r.flags & has_more) == 0) {
        return part.base + part.size;
      }
      RELOCO_ASSIGN_OR_RETURN(part, next_part(part));
    }
    return reloco::unexpected(error::io_error);
  }

  /** @brief The name and type of a record: its number, or nothing if it is not shown. */
  [[nodiscard]] RELOCO_NOINLINE result<optional<std::uint64_t>> describe(std::uint64_t id, const record &r,
                                                                         dir_entry &out) noexcept {
    if (r.name_length == 1) {
      array<std::byte, 1> name{};
      RELOCO_RETURN_IF_ERROR(disk_.read(id + 33, name));
      if (name[0] == std::byte{0} || name[0] == std::byte{1}) {
        return optional<std::uint64_t>(); // "." and ".."
      }
    }
    out.name_length = 0;
    out.type = (r.flags & is_directory) != 0 ? file_type::directory : file_type::regular;
    if (names_ == iso_names::rock_ridge) {
      RELOCO_ASSIGN_OR_RETURN(const extras x, look(id, r, out));
      if (x.moved) {
        return optional<std::uint64_t>();
      }
      out.type = x.typed ? x.type : out.type;
      id = x.child != 0 ? x.child : id;
      if (x.named && out.name_length != 0) {
        return optional<std::uint64_t>(id);
      }
    }
    RELOCO_RETURN_IF_ERROR(names_ == iso_names::joliet ? take_joliet_name(id, r, out) : take_plain_name(r, out));
    return optional<std::uint64_t>(id);
  }
  /** @brief Without the version (";1"), and without a dot that has nothing behind it. */
  [[nodiscard]] result<void> take_plain_name(const record &r, dir_entry &out) noexcept {
    RELOCO_RETURN_IF_ERROR(disk_.read(r.data.record + 33, name_room(out, r.name_length)));
    std::size_t size = r.name_length;
    for (std::size_t i = 0; i < size; ++i) {
      char &c = out.name[i];
      if (c == ';') {
        size = i;
        break;
      }
      c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    if (size > 1 && out.name[size - 1] == '.') {
      --size;
    }
    out.name_length = static_cast<std::uint8_t>(size);
    return {};
  }
  /** @brief From UTF-16 with the high byte first; cut after 255 bytes. */
  [[nodiscard]] RELOCO_NOINLINE result<void> take_joliet_name(std::uint64_t id, const record &r,
                                                              dir_entry &out) noexcept {
    std::size_t size = 0;
    std::uint32_t high = 0;
    for (std::size_t i = 0; i + 1 < r.name_length; i += 2) {
      array<std::byte, 2> raw{};
      RELOCO_RETURN_IF_ERROR(disk_.read(id + 33 + i, raw));
      std::uint32_t c = std::to_integer<std::uint32_t>(raw[0]) << 8U | std::to_integer<std::uint32_t>(raw[1]);
      if (c == ';') {
        break;
      }
      if (c >= 0xD800 && c < 0xDC00) {
        high = c;
        continue;
      }
      if (c >= 0xDC00 && c < 0xE000) {
        c = high != 0 ? 0x10000U + ((high - 0xD800U) << 10U) + (c - 0xDC00U) : 0xFFFDU;
      }
      high = 0;
      const std::size_t n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
      if (size + n > max_name_length) {
        break;
      }
      constexpr array<std::uint32_t, 5> first{{0, 0, 0xC0, 0xE0, 0xF0}};
      for (std::size_t k = n; k-- > 1;) {
        out.name[size + k] = static_cast<char>(0x80U | (c & 0x3FU));
        c >>= 6U;
      }
      out.name[size] = static_cast<char>(first[n] | c);
      size += n;
    }
    out.name_length = static_cast<std::uint8_t>(size);
    return {};
  }

  // Rock Ridge.

  [[nodiscard]] entries entries_of(std::uint64_t id, const record &r) const noexcept {
    const std::size_t begin =
        reloco::saturating_sum(33U, r.name_length, r.name_length % 2 == 0 ? 1U : 0U, id == root_ ? 0U : skip_);
    entries e;
    e.at = id + begin;
    e.left = begin < r.length ? r.length - begin : 0;
    return e;
  }
  /** @brief Goes to the next entry, if there is one. */
  [[nodiscard]] RELOCO_NOINLINE result<bool> advance(entries &e) noexcept {
    for (;;) {
      if (e.left < 4) {
        if (e.next_left == 0) {
          return false;
        }
        if (++e.jumps > 32) { // in a circle
          e.damaged = true;
          return false;
        }
        e.at = e.next_at;
        e.left = e.next_left;
        e.next_left = 0;
        continue;
      }
      array<std::byte, 28> raw{};
      RELOCO_RETURN_IF_ERROR(disk_.read(e.at, raw.as_span().first(4)));
      const auto length = std::to_integer<std::size_t>(raw[2]);
      const auto what = le_at<std::uint16_t>(raw, 0);
      if (what == 0 || length == 0 || what == name_of('S', 'T')) { // the rest is empty
        e.left = 0;
        continue;
      }
      if (length < 4 || length > e.left) {
        e.damaged = true;
        return false;
      }
      e.what = what;
      e.data = e.at + 4;
      e.size = length - 4;
      e.at += length;
      e.left -= length;
      if (what != name_of('C', 'E') || length < raw.size()) {
        return true;
      }
      RELOCO_RETURN_IF_ERROR(disk_.read(e.data, raw.as_span().first(24)));
      e.next_at = std::uint64_t{le_at<std::uint32_t>(raw, 0)} * block_size_ + le_at<std::uint32_t>(raw, 8);
      e.next_left = le_at<std::uint32_t>(raw, 16);
    }
  }
  [[nodiscard]] RELOCO_NOINLINE result<void> find_rock_ridge() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const record r, read_record(root_));
    entries e = entries_of(root_, r);
    RELOCO_ASSIGN_OR_RETURN(bool more, advance(e));
    array<std::byte, 3> raw{};
    if (!more || e.what != name_of('S', 'P') || e.size < raw.size()) {
      return {};
    }
    RELOCO_RETURN_IF_ERROR(disk_.read(e.data, raw));
    if (raw[0] != std::byte{0xBE} || raw[1] != std::byte{0xEF}) {
      return {};
    }
    while (more) { // others use such entries as well, but they do not have the type of a file
      if (e.what == name_of('P', 'X')) {
        names_ = iso_names::rock_ridge;
        skip_ = std::to_integer<std::size_t>(raw[2]);
        return {};
      }
      RELOCO_ASSIGN_OR_RETURN(more, advance(e));
    }
    return {};
  }
  /** @brief Reads all entries of a record: with @p out for a list, which gets its name, or else to open it. */
  [[nodiscard]] RELOCO_NOINLINE result<extras> look(std::uint64_t id, const record &r,
                                                    optional<dir_entry &> out) noexcept {
    extras x;
    entries e = entries_of(id, r);
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const bool more, advance(e));
      if (!more) {
        if (e.damaged && !out) { // in a list, it hides nothing else
          return reloco::unexpected(error::io_error);
        }
        break;
      }
      array<std::byte, 4> raw{};
      const std::size_t some = std::min(e.size, raw.size());
      switch (e.what) {
      case name_of('N', 'M'):
        if (out && e.size > 1) {
          RELOCO_RETURN_IF_ERROR(take_name(e, *out));
          x.named = true;
        }
        break;
      case name_of('P', 'X'):
        RELOCO_RETURN_IF_ERROR(disk_.read(e.data, raw.as_span().first(some)));
        x.type = type_of(le_at<std::uint32_t>(raw, 0));
        x.typed = true;
        break;
      case name_of('C', 'L'):
        RELOCO_RETURN_IF_ERROR(disk_.read(e.data, raw.as_span().first(some)));
        x.child = std::uint64_t{le_at<std::uint32_t>(raw, 0)} * block_size_;
        break;
      case name_of('R', 'E'):
        x.moved = true;
        break;
      case name_of('Z', 'F'):
        x.packed = true;
        break;
      default:
        break;
      }
    }
    if (x.child != 0) {
      x.type = file_type::directory;
      x.typed = true;
    }
    if (x.type == file_type::symlink && !out) {
      joiner count{span<char>()};
      RELOCO_RETURN_IF_ERROR(join_target(entries_of(id, r), count));
      x.target = count.size();
    }
    return x;
  }
  [[nodiscard]] static file_type type_of(std::uint32_t mode) noexcept {
    switch (mode & 0170000U) {
    case 0040000U:
      return file_type::directory;
    case 0100000U:
      return file_type::regular;
    case 0120000U:
      return file_type::symlink;
    default:
      return file_type::other;
    }
  }
  /** @brief Adds a part of a name; cut after 255 bytes. */
  [[nodiscard]] result<void> take_name(const entries &e, dir_entry &out) noexcept {
    const std::size_t size = std::min(e.size - 1, max_name_length - out.name_length);
    RELOCO_RETURN_IF_ERROR(
        disk_.read(e.data + 1, out.name.as_span().subspan(out.name_length, size).as_writable_bytes()));
    out.name_length = static_cast<std::uint8_t>(out.name_length + size);
    return {};
  }
  /** @brief Puts the target of a link together, whose parts are apart. */
  [[nodiscard]] RELOCO_NOINLINE result<void> join_target(entries e, joiner &out) noexcept {
    bool slash = false; // before the next part
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const bool more, advance(e));
      if (!more) {
        return {};
      }
      if (e.what != name_of('S', 'L')) {
        continue;
      }
      for (std::size_t at = 1; at + 2 <= e.size;) {
        array<std::byte, 2> head{};
        RELOCO_RETURN_IF_ERROR(disk_.read(e.data + at, head));
        const auto flags = std::to_integer<unsigned>(head[0]);
        std::size_t left = std::to_integer<std::size_t>(head[1]);
        at += head.size();
        if (left > e.size - at) {
          return reloco::unexpected(error::io_error);
        }
        if (slash) {
          out.add('/');
        }
        if ((flags & 2U) != 0) {
          out.add('.');
        } else if ((flags & 4U) != 0) {
          out.add('.');
          out.add('.');
        } else if ((flags & 8U) != 0) {
          out.add('/');
        }
        while (left != 0) {
          array<std::byte, 32> part{};
          const span<std::byte> some = part.as_span().first(std::min(left, part.size()));
          RELOCO_RETURN_IF_ERROR(disk_.read(e.data + at, some));
          out.add(some);
          at += some.size();
          left -= some.size();
        }
        slash = (flags & 1U) == 0 && (flags & 8U) == 0; // else the next is more of this one, or after the root
      }
    }
  }

  byte_source disk_;
  std::uint64_t root_{0};
  std::uint64_t catalog_{0};
  std::uint64_t blocks_{0};
  std::uint32_t block_size_{sector};
  std::size_t skip_{0};
  iso_names names_{iso_names::plain};
  array<char, 32> label_{};
  std::size_t label_size_{0};
};

} // namespace detail::iso

/** @brief An ISO 9660 filesystem on a disk; see the file comment. */
class RELOCO_POINTER iso9660_filesystem : public detail::tree_filesystem<detail::iso::reader> {
public:
  /** @brief @p block has room for a block of the disk: 2048 bytes for a CD drive. Both have to outlive this, as has the
   * disk. */
  iso9660_filesystem(hw::block_device_ref dev RELOCO_LIFETIMEBOUND,
                     reloco::span<std::byte> block RELOCO_LIFETIMEBOUND) noexcept
      : tree_filesystem(detail::iso::reader(dev, block)) {}

  /** @brief Reads what is on the disk; once, before anything else. `invalid_argument` if it is no ISO 9660. */
  [[nodiscard]] reloco::result<void> mount() noexcept { return reader_.mount(); }
  [[nodiscard]] iso_names names() const noexcept { return reader_.names(); }
  /** @brief The name of the disk, such as `DEBIAN_13_AMD64`. */
  [[nodiscard]] reloco::string_view label() const noexcept RELOCO_LIFETIMEBOUND { return reader_.label(); }
  [[nodiscard]] std::uint32_t block_size() const noexcept { return reader_.block_size(); }
  /** @brief How long the filesystem says it is. */
  [[nodiscard]] std::uint64_t size_bytes() const noexcept { return reader_.blocks() * reader_.block_size(); }
  /** @brief The image with the number @p index that a computer can start, or nothing if there are not so many.
   * `bad_message` if the list is damaged. */
  [[nodiscard]] reloco::result<reloco::optional<iso_boot_image>> boot_image(std::size_t index) noexcept {
    return reader_.boot_image(index);
  }
};

template <> struct filesystem_traits<iso9660_filesystem> : detail::tree_traits<iso9660_filesystem> {
  static reloco::result<filesystem_info> try_statfs(iso9660_filesystem &f) noexcept {
    return filesystem_info{f.block_size(), f.size_bytes() / f.block_size(), 0};
  }
};

} // namespace structo::fs
