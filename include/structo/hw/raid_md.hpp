// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file raid_md.hpp
 * @brief Arrays of disks that Linux's md (`mdadm`) knows, too: finds the members, and keeps on them which are up to
 * date.
 *
 * @code
 * const reloco::array<structo::hw::block_device_ref, 3> disks{a, b, c};          // in any order, others among them
 * reloco::array<structo::hw::raid_member, 3> members;
 * auto raid = structo::hw::try_open_md(disks, members, memory);                  // 4 KiB, and those for raid_disk
 * if (raid && raid->needs_scrub()) {
 *   structo::hw::raid_scrub scrub;
 *   while (raid->scrub_some(scrub).value_or(false)) {}                           // the last time it was not closed
 * }
 * const structo::hw::block_device_ref disk = raid->as_block_device();
 * ...
 * auto ok = raid->close();                                                       // so that nobody has to scrub
 * @endcode
 *
 * - RAID 0, 1 and 5 with metadata 1.0, 1.1 or 1.2, which is what `mdadm --create` makes. An array that is just being
 *   reshaped, or that has a journal, a list of bad blocks or disks of different sizes in a RAID 0, is
 *   `unsupported_operation`.
 * - A bitmap of Linux's is not kept up to date. Linux sees that, and does without it once.
 * - `try_make_md` makes a new array.
 *
 * The metadata is not protected: who can write to the disks can write anything.
 */

#include "raid_disk.hpp"

#include <reloco/array.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/endian.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/string_view.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

using md_uuid = reloco::array<std::byte, 16>;

/** @brief What a disk says about the array that it belongs to. Sizes are in sectors of 512 bytes. */
struct md_info {
  md_uuid uuid{};
  std::uint32_t level{0};
  std::uint32_t layout{0};
  std::uint32_t chunk{0};
  std::uint32_t members{0};
  std::uint64_t size{0};        ///< Of each member; 0 for RAID 0.
  std::uint64_t data_begins{0}; ///< On this disk.
  std::uint64_t data_size{0};   ///< On this disk.
  std::uint64_t meta_begins{0}; ///< On this disk.
  std::uint64_t events{0};      ///< The disk with the most is up to date.
  std::uint64_t scrubbed{0};    ///< Copies or parity may differ behind this.
  std::uint64_t rebuilt{0};     ///< All ones: this disk has all data.
  std::uint16_t number{0};      ///< Of this disk; its place is in the list of roles.
};

namespace detail {

inline constexpr std::size_t md_room = 4096; // the metadata, and the largest block

/** @brief The metadata of one disk, in memory. All numbers are little-endian. */
class RELOCO_POINTER md_page {
public:
  static constexpr std::uint32_t magic = 0xa92b4efc;
  static constexpr std::uint32_t with_bitmap = 1, with_recovery = 2, with_raid0_layout = 4096;
  static constexpr std::size_t roles = 256;
  static constexpr std::uint16_t role_missing = 0xfffe, role_spare = 0xffff;

  explicit md_page(span<std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept : bytes_(bytes.first(md_room)) {}

  template <typename T> [[nodiscard]] T get(std::size_t at) const noexcept {
    return reloco::try_load<T, reloco::byte_order::little>(bytes_.subspan(at)).value();
  }
  template <typename T> void set(std::size_t at, T value) const noexcept {
    reloco::try_store<reloco::byte_order::little>(bytes_.subspan(at), value).value();
  }
  [[nodiscard]] std::uint16_t role(std::size_t number) const noexcept {
    return number < count() ? get<std::uint16_t>(roles + 2 * number) : role_spare;
  }
  void set_role(std::size_t number, std::uint16_t role) const noexcept { set(roles + 2 * number, role); }
  [[nodiscard]] std::uint32_t count() const noexcept {
    return std::min<std::uint32_t>(get<std::uint32_t>(220), (md_room - roles) / 2);
  }
  [[nodiscard]] span<std::byte> bytes() const noexcept RELOCO_LIFETIMEBOUND { return bytes_; }

  [[nodiscard]] std::uint32_t checksum() const noexcept {
    const std::size_t size = roles + 2 * std::size_t{count()};
    std::uint64_t sum = 0;
    for (std::size_t at = 0; at + 4 <= size; at += 4) {
      sum += at == 216 ? 0 : get<std::uint32_t>(at);
    }
    if (size % 4 != 0) {
      sum += get<std::uint16_t>(size - 2);
    }
    return static_cast<std::uint32_t>((sum & 0xffffffffU) + (sum >> 32U));
  }

  [[nodiscard]] result<void> read(const block_device_ref &disk, std::uint64_t block) const noexcept {
    return disk.try_read_blocks(block, bytes_);
  }
  /** @brief Writes it, and makes sure that it is there. */
  [[nodiscard]] result<void> write(const block_device_ref &disk, std::uint64_t block) const noexcept {
    set(216, checksum());
    if (auto r = disk.try_write_blocks(block, bytes_); !r) {
      return r;
    }
    return disk.try_flush();
  }

private:
  span<std::byte> bytes_;
};

/** @brief Block sizes that sectors and the metadata can be counted in. */
[[nodiscard]] inline bool md_can_use(const block_device_ref &disk) noexcept {
  const std::size_t size = disk.block_size();
  return size >= 512 && size <= md_room && (size & (size - 1)) == 0;
}

/** @brief Reads what is at @p sector to @p page, and checks whether it is the metadata and makes sense. */
[[nodiscard]] RELOCO_NOINLINE inline result<md_info> md_read_at(const block_device_ref &disk, std::uint64_t sector,
                                                                const md_page &page) noexcept {
  const std::uint64_t in_block = disk.block_size() / 512;
  const std::uint64_t sectors = reloco::saturating_product(disk.block_count(), in_block);
  if (sector % in_block != 0) {
    return reloco::unexpected(error::not_found);
  }
  if (auto r = page.read(disk, sector / in_block); !r) {
    return reloco::unexpected(r.error());
  }
  if (page.get<std::uint32_t>(0) != md_page::magic || page.get<std::uint32_t>(4) != 1 ||
      page.get<std::uint64_t>(144) != sector || page.get<std::uint32_t>(220) > (md_room - md_page::roles) / 2 ||
      page.get<std::uint32_t>(216) != page.checksum()) {
    return reloco::unexpected(error::not_found);
  }
  if ((page.get<std::uint32_t>(8) & ~(md_page::with_bitmap | md_page::with_recovery | md_page::with_raid0_layout)) !=
      0) {
    return reloco::unexpected(error::unsupported_operation);
  }
  md_info out;
  out.uuid.as_span().copy_from(page.bytes().subspan(16, 16));
  out.level = page.get<std::uint32_t>(72);
  out.layout = page.get<std::uint32_t>(76);
  out.size = page.get<std::uint64_t>(80);
  out.chunk = page.get<std::uint32_t>(88);
  out.members = page.get<std::uint32_t>(92);
  out.data_begins = page.get<std::uint64_t>(128);
  out.data_size = page.get<std::uint64_t>(136);
  out.meta_begins = sector;
  out.events = page.get<std::uint64_t>(200);
  out.scrubbed = page.get<std::uint64_t>(208);
  out.rebuilt =
      (page.get<std::uint32_t>(8) & md_page::with_recovery) != 0 ? page.get<std::uint64_t>(152) : ~std::uint64_t{0};
  const std::uint32_t number = page.get<std::uint32_t>(160);
  if (out.data_begins % in_block != 0 || out.data_begins > sectors || out.data_size > sectors - out.data_begins ||
      out.size > out.data_size || out.chunk % in_block != 0 || number >= page.count() ||
      out.meta_begins > reloco::saturating_product(std::uint64_t{0xffffffff}, in_block)) {
    return reloco::unexpected(error::invalid_argument);
  }
  out.number = static_cast<std::uint16_t>(number);
  return out;
}

/** @brief The metadata of @p disk, wherever it is; `not_found` if there is none. */
[[nodiscard]] inline result<md_info> md_read(const block_device_ref &disk, const md_page &page) noexcept {
  if (!md_can_use(disk)) {
    return reloco::unexpected(error::not_found);
  }
  const std::uint64_t sectors = reloco::saturating_product(disk.block_count(), disk.block_size() / 512);
  if (sectors < 24) {
    return reloco::unexpected(error::not_found);
  }
  const reloco::array<std::uint64_t, 3> places{8, 0, (sectors - 16) / 8 * 8}; // 1.2, 1.1, 1.0
  for (const std::uint64_t sector : places) {
    if (const auto r = md_read_at(disk, sector, page); r || r.error() != error::not_found) {
      return r;
    }
  }
  return reloco::unexpected(error::not_found);
}

} // namespace detail

/** @brief Keeps on the disks which members are up to date. `try_open_md` makes it. */
class RELOCO_POINTER md_metadata {
public:
  md_metadata(span<std::byte> memory RELOCO_LIFETIMEBOUND, const md_uuid &uuid, std::uint64_t events) noexcept
      : page_(memory), uuid_(uuid), events_(events) {}

  [[nodiscard]] const md_uuid &uuid() const noexcept RELOCO_LIFETIMEBOUND { return uuid_; }

  [[nodiscard]] optional<std::size_t> store(span<const raid_member> members, const raid_status &now) noexcept {
    ++events_;
    for (std::size_t i = 0; i < members.size(); ++i) {
      if (members[i].state != raid_state::missing && !store_one(members, i, now)) {
        return i;
      }
    }
    return nullopt;
  }

  /** @brief The metadata of a good member, with another number, for the disk of member @p i. */
  [[nodiscard]] result<void> add(span<raid_member> members, std::size_t i) noexcept {
    std::size_t from = 0;
    while (from < members.size() && members[from].state != raid_state::good) {
      ++from;
    }
    if (from == members.size() || !detail::md_can_use(members[i].disk) ||
        members[i].disk.block_size() != members[from].disk.block_size()) {
      return reloco::unexpected(error::invalid_argument);
    }
    if (auto r = page_.read(members[from].disk, members[from].meta_block); !r) {
      return r;
    }
    if ((page_.get<std::uint32_t>(8) & detail::md_page::with_bitmap) != 0) {
      return reloco::unexpected(error::unsupported_operation); // it would need one, too
    }
    // A number that nobody has or had, so that a disk that comes back is not mistaken for this one.
    std::uint32_t number = 0;
    while (number < page_.count() && page_.role(number) != detail::md_page::role_spare) {
      ++number;
    }
    if (number == page_.count()) {
      return reloco::unexpected(error::capacity_exceeded);
    }
    const std::uint64_t in_block = members[i].disk.block_size() / 512;
    const std::uint64_t sectors = reloco::saturating_product(members[i].disk.block_count(), in_block);
    const std::uint64_t begins = page_.get<std::uint64_t>(128);
    std::uint64_t meta = page_.get<std::uint64_t>(144);
    std::uint64_t size = page_.get<std::uint64_t>(136);
    if (meta > begins) { // 1.0, behind the data
      meta = sectors < 24 ? 0 : (sectors - 16) / 8 * 8;
      size = std::min(size, meta > begins ? meta - begins : 0);
    }
    if (begins > sectors || size > sectors - begins) {
      size = begins > sectors ? 0 : sectors - begins;
    }
    if (size < page_.get<std::uint64_t>(80) || meta / in_block > 0xffffffffU) {
      return reloco::unexpected(error::invalid_argument); // the disk is too small
    }
    page_.set(136, size);
    page_.set(144, meta);
    page_.set(160, number);
    set_device_uuid(number);
    page_.set(184, std::uint64_t{0}); // no list of bad blocks
    members[i].number = static_cast<std::uint16_t>(number);
    members[i].first_block = begins / in_block;
    members[i].meta_block = static_cast<std::uint32_t>(meta / in_block);
    page_.set(200, std::uint64_t{0}); // out of date, until store
    return page_.write(members[i].disk, members[i].meta_block);
  }

private:
  [[nodiscard]] result<void> store_one(span<const raid_member> members, std::size_t i,
                                       const raid_status &now) noexcept {
    const raid_member &m = members[i];
    const std::uint64_t in_block = m.disk.block_size() / 512;
    if (auto r = page_.read(m.disk, m.meta_block); !r) {
      return r;
    }
    if (page_.get<std::uint32_t>(0) != detail::md_page::magic || !same_uuid()) {
      return reloco::unexpected(error::io_error); // that is another disk now
    }
    for (std::size_t n = 0; n < page_.count(); ++n) {
      const std::uint16_t role = page_.role(n);
      if (role < members.size() && (members[role].state == raid_state::missing || members[role].number != n)) {
        page_.set_role(n, detail::md_page::role_missing);
      }
    }
    for (std::size_t role = 0; role < members.size(); ++role) {
      if (members[role].state != raid_state::missing) {
        page_.set_role(members[role].number, static_cast<std::uint16_t>(role));
      }
    }
    const std::uint32_t features = page_.get<std::uint32_t>(8);
    const bool rebuilding = m.state == raid_state::rebuilding;
    page_.set(8, rebuilding ? features | detail::md_page::with_recovery : features & ~detail::md_page::with_recovery);
    page_.set(152, rebuilding ? m.rebuilt * in_block : std::uint64_t{0});
    page_.set(200, events_);
    page_.set(208, now.clean ? ~std::uint64_t{0} : std::uint64_t{0});
    return page_.write(m.disk, m.meta_block);
  }
  [[nodiscard]] bool same_uuid() const noexcept {
    for (std::size_t i = 0; i < uuid_.size(); ++i) {
      if (page_.get<std::byte>(16 + i) != uuid_[i]) {
        return false;
      }
    }
    return true;
  }
  /** @brief Only has to be another one than those of the array's other disks, now and before. */
  void set_device_uuid(std::uint32_t number) const noexcept {
    const std::uint64_t mixed = (events_ << 16U ^ number) * 0x9e3779b97f4a7c15U;
    page_.set(168, page_.get<std::uint64_t>(16) ^ mixed);
    page_.set(176, page_.get<std::uint64_t>(24) ^ (events_ << 16U | number));
  }

  detail::md_page page_;
  md_uuid uuid_;
  std::uint64_t events_;
};
using md_disk = raid_disk<md_metadata>;

struct md_options {
  /** @brief Only the array with this name; otherwise that of the first disk that has one. */
  optional<md_uuid> uuid{};
  /** @brief Also opens a RAID 5 that lacks a member and was not closed. Some blocks may have wrong data then. */
  bool force{false};
};

/** @brief What @p disk says about its array; `not_found` if it has none. @p memory has 4096 bytes. */
[[nodiscard]] inline result<md_info> try_read_md(const block_device_ref &disk, span<std::byte> memory) noexcept {
  if (memory.size() < detail::md_room) {
    return reloco::unexpected(error::capacity_exceeded);
  }
  return detail::md_read(disk, detail::md_page(memory));
}

namespace detail {
/** @brief Finds the member with the newest metadata. */
[[nodiscard]] RELOCO_NOINLINE inline result<std::size_t> md_newest(span<const block_device_ref> disks,
                                                                   const md_options &options, const md_page &page,
                                                                   md_info &newest) noexcept {
  std::size_t at = disks.size();
  for (std::size_t i = 0; i < disks.size(); ++i) {
    const auto info = md_read(disks[i], page);
    if (!info) {
      if (at == disks.size() && info.error() == error::unsupported_operation) {
        return reloco::unexpected(info.error());
      }
      continue; // others may do
    }
    if (at == disks.size() ? options.uuid && *options.uuid != info->uuid : newest.uuid != info->uuid) {
      continue;
    }
    if (at == disks.size() || info->events > newest.events) {
      newest = *info;
      at = i;
    }
  }
  if (at == disks.size()) {
    return reloco::unexpected(error::not_found);
  }
  return at;
}

/** @brief Fills in the members; how much each has, in sectors. */
[[nodiscard]] RELOCO_NOINLINE inline result<std::uint64_t> md_find_members(span<const block_device_ref> disks,
                                                                           std::size_t newest_at, const md_info &newest,
                                                                           const md_page &page,
                                                                           span<raid_member> members) noexcept {
  std::uint64_t size = newest.level == 0 ? newest.data_size / newest.chunk * newest.chunk : newest.size;
  for (std::size_t i = 0; i < disks.size(); ++i) {
    const auto info = md_read(disks[i], page);
    // One change may be on some disks only.
    if (!info || info->uuid != newest.uuid || reloco::saturating_sum(info->events, 1U) < newest.events) {
      continue;
    }
    if (info->level != newest.level || info->members != newest.members || info->chunk != newest.chunk ||
        info->size != newest.size) {
      return reloco::unexpected(error::invalid_argument);
    }
    if (newest.level == 0 && info->data_size / newest.chunk * newest.chunk != size) {
      return reloco::unexpected(error::unsupported_operation);
    }
    // The newest knows who was left out.
    if (auto r = page.read(disks[newest_at], newest.meta_begins / (disks[newest_at].block_size() / 512)); !r) {
      return reloco::unexpected(r.error());
    }
    const std::uint16_t role = page.role(info->number);
    if (role >= members.size()) {
      continue;
    }
    if (members[role].state != raid_state::missing) {
      return reloco::unexpected(error::invalid_argument); // two for one place
    }
    const std::uint64_t in_block = disks[i].block_size() / 512;
    members[role].disk = disks[i];
    members[role].first_block = info->data_begins / in_block;
    members[role].meta_block = static_cast<std::uint32_t>(info->meta_begins / in_block);
    members[role].number = info->number;
    members[role].state = info->rebuilt >= size ? raid_state::good : raid_state::rebuilding;
    members[role].rebuilt = info->rebuilt >= size ? 0 : info->rebuilt / in_block;
  }
  return size;
}
} // namespace detail

namespace detail {
struct md_array {
  raid_shape shape{};
  std::size_t count{0};
  md_uuid uuid{};
  std::uint64_t events{0};
};
/** @brief Fills in @p out and the members. */
[[nodiscard]] RELOCO_NOINLINE inline result<void> md_find(span<const block_device_ref> disks, span<raid_member> members,
                                                          const md_page &page, const md_options &options,
                                                          md_array &out) noexcept {
  md_info newest;
  const auto at = md_newest(disks, options, page, newest);
  if (!at) {
    return reloco::unexpected(at.error());
  }
  if ((newest.level != 0 && newest.level != 1 && newest.level != 5) || (newest.level == 5 && newest.layout != 2)) {
    return reloco::unexpected(error::unsupported_operation);
  }
  if (newest.members == 0 || (newest.level != 1 && newest.chunk == 0)) {
    return reloco::unexpected(error::invalid_argument);
  }
  if (newest.members > members.size()) {
    return reloco::unexpected(error::capacity_exceeded);
  }
  members = members.first(newest.members);
  out.count = newest.members;
  for (raid_member &m : members) {
    m = raid_member{};
    m.state = raid_state::missing;
  }
  const auto size = md_find_members(disks, *at, newest, page, members);
  if (!size) {
    return reloco::unexpected(size.error());
  }
  std::size_t good = 0;
  for (const raid_member &m : members) {
    good += m.state == raid_state::good ? 1U : 0U;
  }
  out.uuid = newest.uuid;
  out.events = newest.events;
  const std::uint64_t in_block = disks[*at].block_size() / 512;
  raid_shape &shape = out.shape;
  shape.level = newest.level == 0 ? raid_level::stripe : newest.level == 1 ? raid_level::mirror : raid_level::parity;
  shape.chunk_blocks = static_cast<std::uint32_t>(newest.chunk / in_block);
  shape.member_blocks = *size / in_block;
  shape.needs_scrub = newest.level != 0 && newest.scrubbed < *size;
  if (shape.needs_scrub && newest.level == 5 && good != members.size() && !options.force) {
    return reloco::unexpected(error::state_not_recoverable);
  }
  return {};
}
} // namespace detail

/** @brief Opens the array whose members are among @p disks. @p members has room for all of them; what is in it does not
 * matter. @p memory has 4096 bytes and those that `raid_disk` wants.
 *
 * `not_found` if no disk belongs to an array, `state_not_recoverable` if too many are missing, or if a RAID 5 lacks one
 * and was not closed (`md_options::force`), `capacity_exceeded` if there is not enough room, `unsupported_operation`
 * as in the file comment. The disks stay in use, but not the list of them. Nothing is written before the array is. */
[[nodiscard]] inline result<md_disk> try_open_md(span<const block_device_ref> disks,
                                                 span<raid_member> members RELOCO_LIFETIMEBOUND,
                                                 span<std::byte> memory RELOCO_LIFETIMEBOUND,
                                                 const md_options &options = {}) noexcept {
  if (memory.size() < detail::md_room) {
    return reloco::unexpected(error::capacity_exceeded);
  }
  const span<std::byte> own = memory.first(detail::md_room);
  detail::md_array found;
  if (auto r = detail::md_find(disks, members, detail::md_page(own), options, found); !r) {
    return reloco::unexpected(r.error());
  }
  return md_disk::try_create(found.shape, members.first(found.count), memory.subspan(detail::md_room),
                             md_metadata(own, found.uuid, found.events));
}

struct md_plan {
  raid_level level{raid_level::mirror};
  std::uint32_t chunk_size{64 * 1024}; ///< In bytes, a power of two from 4096; not for `mirror`.
  md_uuid uuid{};                      ///< Has to be another one for each array: random bytes.
  reloco::string_view name{};          ///< Up to 32 bytes.
  bool clean{false};                   ///< All disks have the same data, such as zeros: the array needs no scrubbing.
};

/** @brief Makes a new array of @p disks, in this order, with metadata 1.2: what they had is lost. Then open it with
 * `try_open_md`, and scrub it with `repair`, unless it is `clean` or a `stripe`. @p memory has 4096 bytes. */
[[nodiscard]] inline result<void> try_make_md(const md_plan &plan, span<const block_device_ref> disks,
                                              span<std::byte> memory) noexcept {
  constexpr std::uint64_t begins = 2048; // where mdadm lets the data begin
  const bool mirror = plan.level == raid_level::mirror;
  const std::uint64_t chunk = mirror ? 0 : plan.chunk_size / 512;
  if (memory.size() < detail::md_room) {
    return reloco::unexpected(error::capacity_exceeded);
  }
  if (disks.size() < (plan.level == raid_level::parity ? 3U : 1U) || disks.size() > 384 || plan.name.size() > 32 ||
      (!mirror && (plan.chunk_size < 4096 || (plan.chunk_size & (plan.chunk_size - 1)) != 0))) {
    return reloco::unexpected(error::invalid_argument);
  }
  std::uint64_t size = ~std::uint64_t{0};
  for (const block_device_ref &disk : disks) {
    if (!detail::md_can_use(disk) || disk.block_size() != disks[0].block_size() || disk.size_bytes() / 512 <= begins) {
      return reloco::unexpected(error::invalid_argument);
    }
    size = std::min(size, disk.size_bytes() / 512 - begins);
  }
  size -= size % (mirror ? 8 : chunk);
  if (size == 0) {
    return reloco::unexpected(error::invalid_argument);
  }
  const detail::md_page page(memory);
  for (std::size_t i = 0; i < disks.size(); ++i) {
    page.bytes().fill(std::byte{0});
    page.set(0, detail::md_page::magic);
    page.set(4, std::uint32_t{1});
    page.set(8, plan.level == raid_level::stripe ? detail::md_page::with_raid0_layout : 0U);
    page.bytes().subspan(16, 16).copy_from(plan.uuid.as_span());
    page.bytes().subspan(32, plan.name.size()).copy_from(plan.name.as_bytes());
    page.set(72, plan.level == raid_level::stripe ? 0U : mirror ? 1U : 5U);
    page.set(76, plan.level == raid_level::stripe ? 1U : mirror ? 0U : 2U);
    page.set(80, plan.level == raid_level::stripe ? std::uint64_t{0} : size);
    page.set(88, static_cast<std::uint32_t>(chunk));
    page.set(92, static_cast<std::uint32_t>(disks.size()));
    page.set(128, begins);
    page.set(136, size);
    page.set(144, std::uint64_t{8});
    page.set(160, static_cast<std::uint32_t>(i));
    page.bytes().subspan(168, 16).copy_from(plan.uuid.as_span());
    page.set(168, static_cast<std::uint16_t>(page.get<std::uint16_t>(168) ^ (i + 1)));
    page.set(200, std::uint64_t{1});
    page.set(208, plan.clean || plan.level == raid_level::stripe ? ~std::uint64_t{0} : std::uint64_t{0});
    const std::uint32_t count = std::max<std::uint32_t>(128, static_cast<std::uint32_t>(disks.size() + 16));
    page.set(220, count);
    for (std::uint32_t n = 0; n < count; ++n) {
      page.set_role(n, n < disks.size() ? static_cast<std::uint16_t>(n) : detail::md_page::role_spare);
    }
    if (auto r = page.write(disks[i], 4096 / disks[i].block_size()); !r) {
      return r;
    }
  }
  return {};
}

} // namespace structo::hw
