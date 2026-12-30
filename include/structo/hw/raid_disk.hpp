// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file raid_disk.hpp
 * @brief One disk made of several: RAID 0, 1 and 5, with the data where Linux's md has it.
 *
 * @code
 * reloco::array<structo::hw::raid_member, 3> members{{{disk_a}, {disk_b}, {disk_c}}};
 * structo::hw::raid_shape shape;
 * shape.level = structo::hw::raid_level::parity;
 * shape.member_blocks = 1'000'000;                                                // of each disk
 * auto raid = structo::hw::raid_disk<>::try_create(shape, members, memory);       // memory: 64 KiB, for example
 * const structo::hw::block_device_ref disk = raid->as_block_device();
 * ...
 * auto ok = raid->close();                                                        // nothing is written any more
 * @endcode
 *
 * - `stripe` (RAID 0) is only faster: with one disk lost, everything is. `mirror` (RAID 1) lives while one disk does.
 *   `parity` (RAID 5) survives the loss of any one of its three or more disks.
 * - What a disk cannot read comes from the others, and is written to it again. A disk that cannot write is left out
 * from then on, if the others are enough; otherwise the call fails.
 * - `replace` gives the array a new disk in place of a lost one, and `rebuild_some` fills it, a part with each call, in
 *   between which the array is used as always.
 * - `scrub_some` compares all copies, or the parity with the data. Without `repair` it only counts what differs.
 *
 * Who is out of date must be remembered: a disk that was left out and comes back with old data would destroy the array,
 * and after a crash or a loss of power while something was written, copies and parity may differ. `raid_md.hpp` keeps
 * this on the disks, as Linux does, and finds the members itself: use that. This header alone, with `no_raid_metadata`,
 * is for those who keep it elsewhere.
 *
 * @note After such a crash RAID 5 has the "write hole": as long as the parity was not scrubbed, a lost disk's data may
 * come back wrong, also where nothing had been written. So scrub with `repair` before anything else happens to a disk.
 */

#include "block_device_ref.hpp"

#include <reloco/cell.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace structo::hw {

enum class raid_level : std::uint8_t {
  stripe, ///< RAID 0.
  mirror, ///< RAID 1.
  parity, ///< RAID 5, left-symmetric.
};

enum class raid_state : std::uint8_t {
  good,
  rebuilding, ///< It has the right data up to `raid_member::rebuilt`.
  missing,    ///< Lost, or never there: it is not used.
};

/** @brief A disk of the array. */
struct RELOCO_POINTER raid_member {
  block_device_ref disk{};
  std::uint64_t first_block{0}; ///< Where its part of the array begins.
  raid_state state{raid_state::good};
  std::uint64_t rebuilt{0};    ///< In blocks, while it is `rebuilding`.
  std::uint32_t meta_block{0}; ///< For the metadata: where it is on this disk.
  std::uint16_t number{0};     ///< For the metadata: what it calls this disk.
};

struct raid_shape {
  raid_level level{raid_level::mirror};
  std::uint32_t chunk_blocks{128}; ///< Blocks in a row on one disk; not for `mirror`.
  std::uint64_t member_blocks{0};  ///< What each disk gives, without the last part of a chunk.
  bool needs_scrub{false};         ///< It was not closed: copies or parity may differ.
};

/** @brief What the metadata has to keep, besides the state of each member. */
struct raid_status {
  bool clean{true}; ///< Copies and parity are right.
};

/** @brief What is wrong with the array is not kept anywhere. */
struct no_raid_metadata {
  /** @brief Writes to every member that is not `missing`, and makes sure it stays there. The first one that fails. */
  [[nodiscard]] optional<std::size_t> store(span<const raid_member> /*members*/, const raid_status & /*now*/) noexcept {
    return nullopt;
  }
  /** @brief Prepares the disk of member @p i, which is new; may set where its part begins. */
  [[nodiscard]] result<void> add(span<raid_member> /*members*/, std::size_t /*i*/) noexcept { return {}; }
};

/** @brief How far `scrub_some` is. */
struct raid_scrub {
  bool repair{true};
  std::uint64_t next{0};      ///< The next block of each member.
  std::uint64_t different{0}; ///< Blocks (of a member) where copies or parity were wrong.
};

namespace detail {
inline void raid_xor(span<std::byte> to, span<const std::byte> from) noexcept {
  RELOCO_ASSERT(to.size() == from.size(), "raid_disk: blocks of different sizes");
  RELOCO_UNSAFE("both have the size that the loop ends at") {
    for (std::size_t i = 0; i < to.size(); ++i) {
      to.unchecked_at(i) ^= from.unchecked_at(i);
    }
  }
}
} // namespace detail

namespace detail {

/** @brief What `raid_disk` does; see there. */
template <typename Metadata> class RELOCO_POINTER raid_core {
public:
  raid_core(const raid_shape &shape, span<raid_member> members RELOCO_LIFETIMEBOUND,
            Metadata metadata RELOCO_LIFETIMEBOUND) noexcept
      : shape_(shape), members_(members), metadata_(std::move(metadata)) {}

  [[nodiscard]] RELOCO_NOINLINE result<void> start(span<std::byte> memory RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    const std::size_t least = shape_.level == raid_level::parity ? 3 : 1;
    if (members_.size() < least || shape_.member_blocks == 0 ||
        (shape_.level != raid_level::mirror && shape_.chunk_blocks == 0)) {
      return reloco::unexpected(error::invalid_argument);
    }
    if (shape_.level != raid_level::mirror) {
      shape_.member_blocks -= shape_.member_blocks % shape_.chunk_blocks;
    }
    if (shape_.member_blocks == 0 ||
        shape_.member_blocks > std::numeric_limits<std::uint64_t>::max() / members_.size()) {
      return reloco::unexpected(error::invalid_argument);
    }
    if (!is_enough(members_.size())) {
      return reloco::unexpected(error::state_not_recoverable);
    }
    for (std::size_t i = 0; i < members_.size(); ++i) {
      if (members_[i].state != raid_state::missing && !fits(i)) {
        return reloco::unexpected(error::invalid_argument);
      }
    }
    if (memory.size() / 2 < block_size_) {
      return reloco::unexpected(error::capacity_exceeded);
    }
    const std::size_t half = memory.size() / 2 - memory.size() / 2 % block_size_;
    first_ = memory.first(half);
    second_ = memory.subspan(half, half);
    return {};
  }

  [[nodiscard]] std::size_t block_size() const noexcept { return block_size_; }
  [[nodiscard]] std::uint64_t block_count() const noexcept { return shape_.member_blocks * data_members(); }
  [[nodiscard]] span<const raid_member> members() const noexcept RELOCO_LIFETIMEBOUND { return members_; }
  [[nodiscard]] bool is_degraded() const noexcept { return count_good() != members_.size(); }
  [[nodiscard]] bool needs_scrub() const noexcept { return shape_.needs_scrub; }

  [[nodiscard]] result<void> remove(std::size_t i) noexcept {
    if (i >= members_.size()) {
      return reloco::unexpected(error::out_of_range);
    }
    return lose(i);
  }

  [[nodiscard]] result<void> replace(std::size_t i, block_device_ref disk RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                     std::uint64_t first_block = 0) noexcept {
    if (i >= members_.size()) {
      return reloco::unexpected(error::out_of_range);
    }
    if (members_[i].state != raid_state::missing || shape_.level == raid_level::stripe) {
      return reloco::unexpected(error::invalid_state);
    }
    raid_member with;
    with.disk = disk;
    with.first_block = first_block;
    members_[i] = with;
    members_[i].state = raid_state::missing;
    auto r = metadata_.add(members_, i);
    if (r && !fits(i)) {
      r = reloco::unexpected(error::invalid_argument);
    }
    if (!r) {
      members_[i].disk = block_device_ref();
      return r;
    }
    members_[i].state = raid_state::rebuilding;
    return store();
  }

  [[nodiscard]] result<bool> rebuild_some() noexcept {
    const std::size_t i = first_rebuilding();
    if (i == members_.size()) {
      return false;
    }
    const std::uint64_t at = members_[i].rebuilt;
    const std::uint64_t n = std::min<std::uint64_t>(second_.size() / block_size_, shape_.member_blocks - at);
    const span<std::byte> part = second_.first(static_cast<std::size_t>(n) * block_size_);
    if (auto r = reconstruct(i, at, part); !r) {
      return reloco::unexpected(r.error());
    }
    if (auto r = write_member(i, at, part); !r) {
      (void)lose(i);
      return reloco::unexpected(r.error());
    }
    members_[i].rebuilt += n;
    changed_ = true;
    if (members_[i].rebuilt != shape_.member_blocks) {
      return true;
    }
    if (auto r = members_[i].disk.try_flush(); !r) {
      (void)lose(i);
      return reloco::unexpected(r.error());
    }
    members_[i].state = raid_state::good;
    if (auto r = store(); !r) {
      return reloco::unexpected(r.error());
    }
    return first_rebuilding() != members_.size();
  }

  [[nodiscard]] result<bool> scrub_some(raid_scrub &scrub) noexcept {
    if (shape_.level == raid_level::parity && is_degraded()) {
      return reloco::unexpected(error::invalid_state);
    }
    if (scrub.next < shape_.member_blocks && shape_.level != raid_level::stripe) {
      std::uint64_t n = std::min<std::uint64_t>(second_.size() / block_size_, shape_.member_blocks - scrub.next);
      if (shape_.level == raid_level::parity) {
        n = std::min(n, shape_.chunk_blocks - scrub.next % shape_.chunk_blocks);
      }
      if (scrub.repair) {
        if (auto r = open(); !r) {
          return reloco::unexpected(r.error());
        }
      }
      const auto size = static_cast<std::size_t>(n) * block_size_;
      auto r = shape_.level == raid_level::parity ? scrub_parity(scrub, size) : scrub_mirror(scrub, size);
      if (!r) {
        return reloco::unexpected(r.error());
      }
      scrub.next += n;
      if (scrub.next < shape_.member_blocks) {
        return true;
      }
    }
    if (scrub.repair || scrub.different == 0) {
      changed_ = changed_ || shape_.needs_scrub;
      shape_.needs_scrub = false;
    }
    return false;
  }

  [[nodiscard]] result<void> close() noexcept {
    if (auto r = flush(); !r) {
      return r;
    }
    if (!open_ && !changed_) {
      return {};
    }
    open_ = false;
    return store();
  }

  [[nodiscard]] result<void> read(std::uint64_t lba, span<std::byte> out) noexcept {
    while (!out.empty()) {
      const std::size_t n = in_a_row(lba, out.size());
      const place p = locate(lba);
      if (auto r = read_part(p.member, p.at, out.first(n)); !r) {
        return r;
      }
      out = out.subspan(n);
      lba += n / block_size_;
    }
    return {};
  }

  [[nodiscard]] result<void> write(std::uint64_t lba, span<const std::byte> data) noexcept {
    if (auto r = open(); !r) {
      return r;
    }
    while (!data.empty()) {
      std::size_t n = in_a_row(lba, data.size());
      const place p = locate(lba);
      result<void> r{};
      if (shape_.level == raid_level::stripe) {
        r = write_member(p.member, p.at, data.first(n));
      } else if (shape_.level == raid_level::mirror) {
        r = write_mirror(p.at, data);
      } else if (is_whole_row(lba, data.size())) {
        n = row_size();
        r = write_row(p.at, data.first(n));
      } else {
        n = std::min(n, second_.size());
        for (const raid_member &m : members_) { // one part for what is rebuilt, one for the rest
          if (m.state == raid_state::rebuilding && p.at < m.rebuilt && m.rebuilt - p.at < n / block_size_) {
            n = static_cast<std::size_t>(m.rebuilt - p.at) * block_size_;
          }
        }
        r = write_parity(p.member, p.at, data.first(n));
      }
      if (!r) {
        return r;
      }
      data = data.subspan(n);
      lba += n / block_size_;
    }
    return {};
  }

  [[nodiscard]] result<void> flush() noexcept {
    for (std::size_t i = 0; i < members_.size(); ++i) {
      if (members_[i].state == raid_state::missing) {
        continue;
      }
      if (const auto r = members_[i].disk.try_flush(); !r && !lose(i)) {
        return r;
      }
    }
    return {};
  }
  [[nodiscard]] bool is_read_only() const noexcept {
    for (const raid_member &m : members_) {
      if (m.state != raid_state::missing && m.disk.is_read_only()) {
        return true;
      }
    }
    return false;
  }

private:
  /** @brief Whether the disk has the blocks that the array wants; the first one says how large blocks are. */
  [[nodiscard]] bool fits(std::size_t i) noexcept {
    const raid_member &m = members_[i];
    const std::size_t size = m.disk.block_size();
    if (block_size_ == 0) {
      block_size_ = size;
    }
    const std::uint64_t has = m.disk.block_count();
    return size != 0 && size == block_size_ && m.rebuilt <= shape_.member_blocks && m.first_block <= has &&
           shape_.member_blocks <= has - m.first_block;
  }

  [[nodiscard]] std::size_t data_members() const noexcept {
    switch (shape_.level) {
    case raid_level::stripe:
      return members_.size();
    case raid_level::parity:
      return members_.size() - 1;
    default:
      return 1;
    }
  }
  [[nodiscard]] std::size_t count_good() const noexcept {
    std::size_t n = 0;
    for (const raid_member &m : members_) {
      n += m.state == raid_state::good ? 1U : 0U;
    }
    return n;
  }
  /** @brief Whether the good members are enough without @p i. */
  [[nodiscard]] bool is_enough(std::size_t without) const noexcept {
    const std::size_t good =
        count_good() - (without < members_.size() && members_[without].state == raid_state::good ? 1U : 0U);
    return good >= data_members();
  }
  [[nodiscard]] std::size_t first_rebuilding() const noexcept {
    std::size_t i = 0;
    while (i < members_.size() && members_[i].state != raid_state::rebuilding) {
      ++i;
    }
    return i;
  }

  /** @brief Whether member @p i has these blocks. */
  [[nodiscard]] bool has(std::size_t i, std::uint64_t at, std::size_t size) const noexcept {
    const raid_member &m = members_[i];
    return m.state == raid_state::good ||
           (m.state == raid_state::rebuilding && reloco::saturating_sum(at, size / block_size_) <= m.rebuilt);
  }
  [[nodiscard]] result<void> read_member(std::size_t i, std::uint64_t at, span<std::byte> out) const noexcept {
    return members_[i].disk.try_read_blocks(members_[i].first_block + at, out);
  }
  [[nodiscard]] result<void> write_member(std::size_t i, std::uint64_t at, span<const std::byte> data) const noexcept {
    return members_[i].disk.try_write_blocks(members_[i].first_block + at, data);
  }

  /** @brief The metadata says how it is now; members where it cannot be written are lost, too. */
  [[nodiscard]] result<void> store() noexcept {
    for (raid_member &m : members_) { // what is said to be rebuilt has to be there
      if (m.state == raid_state::rebuilding && !m.disk.try_flush()) {
        m.state = raid_state::missing;
      }
    }
    raid_status now;
    now.clean = !open_ && !shape_.needs_scrub;
    while (true) {
      const auto bad = metadata_.store(members_, now);
      if (!bad) {
        changed_ = false;
        return {};
      }
      if (members_[*bad].state == raid_state::good && !is_enough(*bad)) {
        changed_ = true;
        return reloco::unexpected(error::io_error);
      }
      members_[*bad].state = raid_state::missing;
    }
  }
  [[nodiscard]] result<void> lose(std::size_t i) noexcept {
    if (members_[i].state == raid_state::missing) {
      return {};
    }
    if (members_[i].state == raid_state::good && !is_enough(i)) {
      return reloco::unexpected(error::state_not_recoverable);
    }
    members_[i].state = raid_state::missing;
    return store();
  }
  /** @brief Before anything is written: from now on, copies and parity may differ. */
  [[nodiscard]] result<void> open() noexcept {
    if (open_ || shape_.level == raid_level::stripe) {
      return {};
    }
    open_ = true;
    auto r = store();
    open_ = r.has_value();
    return r;
  }

  struct place {
    std::size_t member;
    std::uint64_t at;
  };
  /** @brief Where a block is that the array has. */
  [[nodiscard]] place locate(std::uint64_t lba) const noexcept {
    if (shape_.level == raid_level::mirror) {
      return {0, lba};
    }
    const std::uint64_t chunk = lba / shape_.chunk_blocks;
    const std::uint64_t row = chunk / data_members();
    const auto column = static_cast<std::size_t>(chunk % data_members());
    const std::uint64_t at = row * shape_.chunk_blocks + lba % shape_.chunk_blocks;
    return {shape_.level == raid_level::stripe ? column : (parity_of(at) + 1 + column) % members_.size(), at};
  }
  /** @brief The member with the parity for these blocks. */
  [[nodiscard]] std::size_t parity_of(std::uint64_t at) const noexcept {
    return members_.size() - 1 - static_cast<std::size_t>(at / shape_.chunk_blocks % members_.size());
  }
  /** @brief At most @p size bytes from @p lba, all on one member. */
  [[nodiscard]] std::size_t in_a_row(std::uint64_t lba, std::size_t size) const noexcept {
    if (shape_.level == raid_level::mirror) {
      return size;
    }
    const std::uint64_t left = shape_.chunk_blocks - lba % shape_.chunk_blocks;
    return left < size / block_size_ ? static_cast<std::size_t>(left) * block_size_ : size;
  }

  [[nodiscard]] result<void> read_part(std::size_t i, std::uint64_t at, span<std::byte> out) noexcept {
    if (!has(i, at, out.size())) {
      return reconstruct(i, at, out);
    }
    const auto read = read_member(i, at, out);
    if (read) {
      return {};
    }
    if (auto r = reconstruct(i, at, out); !r) {
      return read;
    }
    // Disks replace a bad place when it is written.
    if (!members_[i].disk.is_read_only() && !write_member(i, at, out)) {
      (void)lose(i);
    }
    return {};
  }
  /** @brief What member @p i should have, from the others. Uses `first_`. */
  [[nodiscard]] result<void> reconstruct(std::size_t i, std::uint64_t at, span<std::byte> out) noexcept {
    if (shape_.level == raid_level::mirror) {
      for (std::size_t other = 0; other < members_.size(); ++other) {
        if (other != i && has(other, at, out.size()) && read_member(other, at, out)) {
          return {};
        }
      }
      return reloco::unexpected(error::io_error);
    }
    if (shape_.level == raid_level::stripe) {
      return reloco::unexpected(error::io_error);
    }
    out.fill(std::byte{0});
    return add_others(i, i, at, out);
  }
  /** @brief XORs what all members but two have to @p out, in parts of `first_`. */
  [[nodiscard]] result<void> add_others(std::size_t i, std::size_t j, std::uint64_t at, span<std::byte> out) noexcept {
    while (!out.empty()) {
      const span<std::byte> part = first_.first(std::min(first_.size(), out.size()));
      for (std::size_t other = 0; other < members_.size(); ++other) {
        if (other == i || other == j) {
          continue;
        }
        if (!has(other, at, part.size()) || !read_member(other, at, part)) {
          return reloco::unexpected(error::io_error);
        }
        detail::raid_xor(out.first(part.size()), part);
      }
      out = out.subspan(part.size());
      at += part.size() / block_size_;
    }
    return {};
  }

  /** @brief To all members, also where they are not rebuilt yet. */
  [[nodiscard]] result<void> write_mirror(std::uint64_t at, span<const std::byte> data) noexcept {
    for (std::size_t i = 0; i < members_.size(); ++i) {
      if (members_[i].state == raid_state::missing) {
        continue;
      }
      if (const auto r = write_member(i, at, data); !r && !lose(i)) {
        return r;
      }
    }
    return {};
  }
  /** @brief A part of one chunk, and of the parity. At most as large as `second_`. */
  [[nodiscard]] result<void> write_parity(std::size_t i, std::uint64_t at, span<const std::byte> data) noexcept {
    const std::size_t p = parity_of(at);
    const bool has_parity = has(p, at, data.size());
    if (has_parity) {
      const span<std::byte> parity = second_.first(data.size());
      const span<std::byte> old = first_.first(data.size());
      if (has(i, at, data.size()) && read_member(i, at, old) && read_member(p, at, parity)) {
        detail::raid_xor(parity, old);
        detail::raid_xor(parity, data);
      } else {
        parity.copy_from(data);
        if (auto r = add_others(i, p, at, parity); !r) {
          return r;
        }
      }
    }
    if (has(i, at, data.size())) {
      if (const auto r = write_member(i, at, data); !r && !lose(i)) {
        return r;
      }
    } else if (!has_parity) {
      return reloco::unexpected(error::state_not_recoverable);
    }
    if (has_parity) {
      if (const auto r = write_member(p, at, second_.first(data.size())); !r && !lose(p)) {
        return r;
      }
    }
    return {};
  }

  /** @brief A chunk for each member with data: then nothing has to be read. */
  [[nodiscard]] std::size_t row_size() const noexcept {
    return std::size_t{shape_.chunk_blocks} * block_size_ * data_members();
  }
  [[nodiscard]] bool is_whole_row(std::uint64_t lba, std::size_t size) const noexcept {
    return lba % (std::uint64_t{shape_.chunk_blocks} * data_members()) == 0 &&
           size / block_size_ / data_members() >= shape_.chunk_blocks && first_rebuilding() == members_.size();
  }
  [[nodiscard]] result<void> write_row(std::uint64_t at, span<const std::byte> data) noexcept {
    const std::size_t chunk = reloco::saturating_product(std::size_t{shape_.chunk_blocks}, block_size_);
    const std::size_t p = parity_of(at);
    for (std::size_t d = 0; d < data_members(); ++d) {
      const std::size_t i = (p + 1 + d) % members_.size();
      if (members_[i].state != raid_state::missing) {
        if (const auto r = write_member(i, at, data.nth_chunk(d, chunk)); !r && !lose(i)) {
          return r;
        }
      }
    }
    for (std::size_t from = 0; from < chunk && members_[p].state != raid_state::missing;) {
      const span<std::byte> parity = second_.first(std::min(second_.size(), chunk - from));
      parity.copy_from(data.subspan(from, parity.size()));
      for (std::size_t d = 1; d < data_members(); ++d) {
        detail::raid_xor(parity, data.skip_chunks(d, chunk).subspan(from, parity.size()));
      }
      if (const auto r = write_member(p, at + from / block_size_, parity); !r && !lose(p)) {
        return r;
      }
      from += parity.size();
    }
    return {};
  }

  /** @brief Counts the blocks of @p size bytes that are not the same, or not 0 without @p b. */
  [[nodiscard]] std::uint64_t count_different(span<const std::byte> a, span<const std::byte> b) const noexcept {
    std::uint64_t n = 0;
    for (; !a.empty(); a = a.subspan(block_size_)) {
      std::byte all{0};
      RELOCO_UNSAFE("a has whole blocks, and b is empty or has the same size") {
        for (std::size_t i = 0; i < block_size_; ++i) {
          all |= b.empty() ? a.unchecked_at(i) : a.unchecked_at(i) ^ b.unchecked_at(i);
        }
      }
      n += all != std::byte{0} ? 1U : 0U;
      b = b.empty() ? b : b.subspan(block_size_);
    }
    return n;
  }
  [[nodiscard]] result<void> scrub_mirror(raid_scrub &scrub, std::size_t size) noexcept {
    std::size_t source = members_.size();
    for (std::size_t i = 0; i < members_.size(); ++i) {
      if (members_[i].state != raid_state::good) {
        continue;
      }
      if (source == members_.size()) { // the first one is right, as nobody knows better
        if (auto r = read_part(i, scrub.next, second_.first(size)); !r) {
          return r;
        }
        source = i;
        continue;
      }
      if (auto r = read_part(i, scrub.next, first_.first(size)); !r) {
        return r;
      }
      const std::uint64_t n = count_different(first_.first(size), second_.first(size));
      scrub.different += n;
      if (n != 0 && scrub.repair) {
        if (const auto r = write_member(i, scrub.next, second_.first(size)); !r && !lose(i)) {
          return r;
        }
      }
    }
    return {};
  }
  [[nodiscard]] result<void> scrub_parity(raid_scrub &scrub, std::size_t size) noexcept {
    const span<std::byte> sum = second_.first(size);
    sum.fill(std::byte{0});
    for (std::size_t i = 0; i < members_.size(); ++i) {
      if (read_member(i, scrub.next, first_.first(size))) {
        detail::raid_xor(sum, first_.first(size));
        continue;
      }
      // What it should have, and so everything fits together.
      return read_part(i, scrub.next, sum);
    }
    const std::uint64_t n = count_different(sum, {});
    scrub.different += n;
    if (n == 0 || !scrub.repair) {
      return {};
    }
    const std::size_t p = parity_of(scrub.next);
    if (auto r = read_member(p, scrub.next, first_.first(size)); !r) {
      return r;
    }
    detail::raid_xor(sum, first_.first(size));
    if (const auto r = write_member(p, scrub.next, sum); !r && !lose(p)) {
      return r;
    }
    return {};
  }

  raid_shape shape_;
  span<raid_member> members_;
  Metadata metadata_;
  std::size_t block_size_{0};
  span<std::byte> first_{}; // each for some blocks
  span<std::byte> second_{};
  bool open_{false};    // the metadata says that copies and parity may differ
  bool changed_{false}; // the metadata is not up to date
};

} // namespace detail

/** @brief See the file comment. Its operations are `const`, so that a file system can use the array while you rebuild
 * or scrub it in between; one thread at a time. */
template <typename Metadata = no_raid_metadata> class RELOCO_POINTER raid_disk {
public:
  /** @brief @p members stay in use, in the order of the array; those that are `missing` need no disk. @p memory has
   * room for two blocks at least; with more, disks are asked for larger parts.
   *
   * `invalid_argument` if the shape makes no sense or does not fit to the disks, `capacity_exceeded` for too little
   * memory, and `state_not_recoverable` if too many members are missing. */
  [[nodiscard]] RELOCO_NOINLINE static result<raid_disk>
  try_create(const raid_shape &shape, span<raid_member> members RELOCO_LIFETIMEBOUND,
             span<std::byte> memory RELOCO_LIFETIMEBOUND, Metadata metadata RELOCO_LIFETIMEBOUND = {}) noexcept {
    raid_disk out(shape, members, std::move(metadata));
    if (auto r = out.core_.borrow_mut()->start(memory); !r) {
      return reloco::unexpected(r.error());
    }
    return out;
  }

  /** @brief The array as a disk, while this object lives and stays in place. */
  [[nodiscard]] block_device_ref as_block_device() const & noexcept RELOCO_LIFETIMEBOUND;
  block_device_ref as_block_device() const && = delete;

  [[nodiscard]] std::size_t block_size() const noexcept { return core_.borrow()->block_size(); }
  [[nodiscard]] std::uint64_t block_count() const noexcept { return core_.borrow()->block_count(); }
  [[nodiscard]] std::size_t member_count() const noexcept { return core_.borrow()->members().size(); }
  /** @brief How member @p i is now. */
  [[nodiscard]] raid_state member_state(std::size_t i) const noexcept { return core_.borrow()->members()[i].state; }
  /** @brief How many blocks of a member that is `rebuilding` are done, of `member_blocks`. */
  [[nodiscard]] std::uint64_t member_rebuilt(std::size_t i) const noexcept {
    return core_.borrow()->members()[i].rebuilt;
  }
  /** @brief Whether members are missing or not yet rebuilt. */
  [[nodiscard]] bool is_degraded() const noexcept { return core_.borrow()->is_degraded(); }
  /** @brief Whether the array was not closed the last time: call `scrub_some` with `repair` until it is done. */
  [[nodiscard]] bool needs_scrub() const noexcept { return core_.borrow()->needs_scrub(); }

  /** @brief Leaves member @p i out. `state_not_recoverable` if the others are not enough. */
  [[nodiscard]] result<void> remove(std::size_t i) const noexcept { return core_.borrow_mut()->remove(i); }
  /** @brief Puts @p disk, whose data is lost, in the place of a `missing` member. Then call `rebuild_some`. Without
   * metadata, the array's part of it begins at @p first_block. */
  [[nodiscard]] result<void> replace(std::size_t i, block_device_ref disk RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                     std::uint64_t first_block = 0) const noexcept {
    return core_.borrow_mut()->replace(i, disk, first_block);
  }
  /** @brief Copies or calculates the next part of a member that is new; `false` when there is nothing left to do. */
  [[nodiscard]] result<bool> rebuild_some() const noexcept { return core_.borrow_mut()->rebuild_some(); }
  /** @brief Compares the next part; `false` at the end. RAID 5 can only do that with all members: `invalid_state`. */
  [[nodiscard]] result<bool> scrub_some(raid_scrub &scrub) const noexcept {
    return core_.borrow_mut()->scrub_some(scrub);
  }
  /** @brief Makes sure that everything is on the disks, and notes that copies and parity are right. The array can be
   * used again after that. A good moment is also when nothing was written for a second. */
  [[nodiscard]] result<void> close() const noexcept { return core_.borrow_mut()->close(); }

private:
  friend struct block_device_traits<const raid_disk>;

  raid_disk(const raid_shape &shape, span<raid_member> members RELOCO_LIFETIMEBOUND,
            Metadata metadata RELOCO_LIFETIMEBOUND) noexcept
      : core_(std::in_place, shape, members, std::move(metadata)) {}

  reloco::ref_cell<detail::raid_core<Metadata>> core_;
};

template <typename Metadata> struct block_device_traits<const raid_disk<Metadata>> {
  using disk = const raid_disk<Metadata>;
  static std::size_t block_size(disk &d) noexcept { return d.block_size(); }
  static std::uint64_t block_count(disk &d) noexcept { return d.block_count(); }
  static result<void> try_read_blocks(disk &d, std::uint64_t lba, span<std::byte> out) noexcept {
    return d.core_.borrow_mut()->read(lba, out);
  }
  static result<void> try_write_blocks(disk &d, std::uint64_t lba, span<const std::byte> data) noexcept {
    return d.core_.borrow_mut()->write(lba, data);
  }
  static result<void> try_flush(disk &d) noexcept { return d.core_.borrow_mut()->flush(); }
  static bool is_read_only(disk &d) noexcept { return d.core_.borrow()->is_read_only(); }
};

template <typename Metadata> block_device_ref raid_disk<Metadata>::as_block_device() const & noexcept {
  return block_device_ref(*this);
}

} // namespace structo::hw
