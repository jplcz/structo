// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file nand_disk.hpp
 * @brief `structo::hw::nand_disk`: raw NAND flash as a block device. It spreads the wear over all blocks, does without
 * bad ones, and survives a loss of power.
 *
 * @code
 * static reloco::array<std::byte, 3 * 2048> buffers;                  // three pages
 * structo::hw::nand_disk disk(pages, buffers);                        // `pages`: nand_bch, spi_nand, ... see nand.hpp
 * auto ok = disk.mount();                                             // not_found: never used, or something else
 * if (!ok && ok.error() == reloco::error::not_found)
 *   ok = disk.format();
 * structo::hw::block_device_ref dev(disk);                            // blocks of one page
 * RELOCO_RETURN_IF_ERROR(dev.try_write_blocks(0, data));
 * RELOCO_RETURN_IF_ERROR(dev.try_flush());                            // from here on it is there after a loss of power
 * @endcode
 *
 * What is written goes to the next free page, around all good blocks in turn, so all of them wear alike, whatever is
 * written. Pages are written in groups (of 16, with pages of 2 KiB); the last page of a group says what the others are
 * and has the map of the whole disk, as a tree whose other nodes are in earlier groups. So nothing but the current
 * group is in memory, and finding a block takes a few short reads: at most one for each bit of its number.
 *
 * - **Loss of power**: the disk is as it was at the end of some group. Everything before the last `flush` is there;
 *   of what came after it, the first writes may be, never later ones without the earlier. `mount` writes nothing.
 * - **Cost of `flush`**: it ends the group, and the rest of its pages is not used. Flush seldom.
 * - **Bad blocks**: those marked in the factory are not used. If one fails later, what it was to hold goes to another,
 *   and it is marked once its older contents have been moved. `nand_disk_options::bad_blocks` are planned for.
 * - **Wrong bits**: pages with many of them are written anew with the next write. If a block of data is lost, reading
 * it gives `error::bad_message`, until it is written again.
 * - The size of the disk is less than that of the chip: by the blocks planned for bad ones, the last page of each
 *   group, and an eighth, without which making room would take long.
 * - A single write may have to move the contents of several blocks first, which takes some 100 ms on usual chips.
 *
 * Blocks that were never written read as zeros. One thread at a time.
 *
 * Other errors: `io_error` and the like come from the chip. If `flush` then says `invalid_state`, mount again; the disk
 * is as it was at the end of some group. `bad_message` from `write` or `flush` means that a part of the map is lost:
 * copy what can still be read, and format. `no_space`: more blocks are bad than were planned for.
 */

#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/nand.hpp>

#include <reloco/array.hpp>
#include <reloco/crc.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct nand_disk_options {
  /** @brief How many bad blocks to plan for; 0 for one in 40, as chips promise. The same for `format` and `mount`. */
  std::uint32_t bad_blocks = 0;
};

namespace detail {
/** @brief The numbers of a `nand_disk`, all from the geometry. */
struct nand_layout {
  static constexpr std::size_t header_size = 36;
  static constexpr std::uint32_t reserve = 6; // blocks that are free, being filled, or being emptied

  std::size_t page_size{0};
  std::uint32_t pages_per_block{0};
  std::uint32_t blocks{0};
  std::uint32_t group{0};    // pages
  std::uint32_t depth{0};    // bits of the number of a block of the disk
  std::uint32_t capacity{0}; // blocks of the disk
  std::uint32_t needed{0};   // good blocks for that

  [[nodiscard]] static nand_layout of(const nand_geometry &g, const nand_disk_options &opts) noexcept {
    nand_layout l;
    const std::uint32_t bad = opts.bad_blocks != 0 ? opts.bad_blocks : g.blocks / 40 + 1;
    const bool usable = g.page_size >= 512 && g.page_size % 8 == 0 && g.pages_per_block >= 4 &&
                        (g.pages_per_block & (g.pages_per_block - 1)) == 0 && g.blocks > reserve &&
                        g.blocks - reserve > bad && g.blocks < 0x7FFFFFFFU / g.pages_per_block;
    if (!usable) {
      return l;
    }
    l.page_size = g.page_size;
    l.pages_per_block = g.pages_per_block;
    l.blocks = g.blocks;
    const std::uint64_t all = std::uint64_t{g.blocks - bad - reserve} * g.pages_per_block;
    while (l.depth < 31 && (std::uint32_t{1} << l.depth) < all) {
      ++l.depth;
    }
    std::uint32_t most = std::min<std::uint32_t>(g.pages_per_block, max_group);
    while (most > 2 &&
           reloco::saturating_sum(header_size, reloco::saturating_product(most - 1, l.entry_size())) > g.page_size) {
      most /= 2;
    }
    if (reloco::saturating_sum(header_size, reloco::saturating_product(most - 1, l.entry_size())) > g.page_size) {
      return nand_layout{};
    }
    l.group = most;
    l.needed = g.blocks - bad;
    const auto data = static_cast<std::uint32_t>(all / most * (most - 1));
    l.capacity = data - data / 8;
    return l;
  }
  static constexpr std::uint32_t max_group = 64;
  [[nodiscard]] std::size_t entry_size() const noexcept { return 4 + std::size_t{4} * depth; }
  [[nodiscard]] std::size_t entry_at(std::uint32_t index) const noexcept { return header_size + index * entry_size(); }
};

inline void store_le32(reloco::span<std::byte> out, std::size_t at, std::uint32_t v) noexcept {
  for (std::size_t i = 0; i < 4; ++i) {
    out[at + i] = static_cast<std::byte>(v >> (8U * i) & 0xFFU);
  }
}
[[nodiscard]] inline std::uint32_t load_le32(reloco::span<const std::byte> in, std::size_t at) noexcept {
  std::uint32_t v = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    v |= std::to_integer<std::uint32_t>(in[at + i]) << (8U * i);
  }
  return v;
}
} // namespace detail

/** @brief See the file comment. @tparam Pages Corrected pages, as in `nand.hpp`. */
template <typename Pages> class RELOCO_POINTER nand_disk {
  using error = reloco::error;
  template <typename T> using result = reloco::result<T>;
  using layout = detail::nand_layout;

public:
  /** @param buffers Three pages, which it has for itself. */
  nand_disk(Pages &pages RELOCO_LIFETIMEBOUND, reloco::span<std::byte> buffers RELOCO_LIFETIMEBOUND,
            const nand_disk_options &opts = {}) noexcept
      : pages_(pages), layout_(layout::of(pages.geometry(), opts)) {
    if (layout_.capacity == 0 || buffers.size() / 3 < layout_.page_size) {
      layout_ = {};
      return;
    }
    map_ = buffers.first(layout_.page_size);
    copy_ = buffers.subspan(layout_.page_size, layout_.page_size);
    rescue_ = buffers.subspan(2 * layout_.page_size, layout_.page_size);
  }
  nand_disk(const nand_disk &) = delete;
  nand_disk &operator=(const nand_disk &) = delete;

  /** @brief Looks for the newest group. `not_found` if there is none, `invalid_argument` if the chip or the buffers do
   * not suit, or if the disk was made with other options. */
  [[nodiscard]] result<void> mount() noexcept {
    mounted_ = false;
    if (layout_.capacity == 0) {
      return reloco::unexpected(error::invalid_argument);
    }
    std::uint64_t below = ~std::uint64_t{0};
    for (;;) { // the newest may have been cut off: then the one before
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<newest> n, find_newest(below));
      if (!n.has_value()) {
        return reloco::unexpected(error::not_found);
      }
      RELOCO_ASSIGN_OR_RETURN(const bool whole, take_over(*n));
      if (whole) {
        mounted_ = true;
        return {};
      }
      below = n->sequence;
    }
  }

  /** @brief Makes an empty disk. What was there is gone, though not erased yet. */
  [[nodiscard]] result<void> format() noexcept {
    mounted_ = false;
    if (layout_.capacity == 0) {
      return reloco::unexpected(error::invalid_argument);
    }
    // Every old group has to go, or one of them could be taken for the newest.
    std::uint32_t good = 0;
    for (std::uint32_t b = 0; b < layout_.blocks; ++b) {
      RELOCO_ASSIGN_OR_RETURN(const bool bad, pages_.is_bad(b));
      if (bad) {
        continue;
      }
      if (!pages_.erase(b)) {
        (void)pages_.mark_bad(b);
        continue;
      }
      last_ = b;
      ++good;
    }
    if (good < layout_.needed) {
      return reloco::unexpected(error::no_space);
    }
    // The first group goes to the block behind the last one: the first good one.
    group_at_ = last_ * layout_.pages_per_block; // nothing is in it, but it is as if it were full
    must_leave_ = true;
    sequence_ = 0;
    previous_ = none;
    root_ = none;
    committed_root_ = none;
    count_ = 0;
    free_ = good - 1;
    tail_ = last_;
    committed_tail_ = last_;
    worn_ = none;
    suspects_.fill(none);
    mounted_ = true;
    return checkpoint();
  }

  [[nodiscard]] std::size_t block_size() const noexcept { return layout_.page_size; }
  [[nodiscard]] std::uint32_t block_count() const noexcept { return layout_.capacity; }
  /** @brief Good blocks of the chip that hold nothing now. */
  [[nodiscard]] std::uint32_t free_blocks() const noexcept { return free_; }

  /** @brief Reads one block of the disk, or its first bytes. */
  [[nodiscard]] result<void> read(std::uint32_t block, reloco::span<std::byte> out) noexcept {
    RELOCO_RETURN_IF_ERROR(check(block, out.size()));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t at, find(block));
    if (at == none) {
      out.fill(std::byte{0});
      return {};
    }
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id, id_of(at));
    if ((id & lost) != 0) {
      return reloco::unexpected(error::bad_message);
    }
    return read_page(at, 0, out);
  }
  /** @brief Writes one block. It may be gone after a loss of power until `flush`. */
  [[nodiscard]] result<void> write(std::uint32_t block, reloco::span<const std::byte> data) noexcept {
    RELOCO_RETURN_IF_ERROR(check(block, data.size()));
    if (data.size() != layout_.page_size) {
      return reloco::unexpected(error::invalid_argument);
    }
    RELOCO_RETURN_IF_ERROR(make_room());
    return append(block, data);
  }
  /** @brief Everything that was written is there from now on. */
  [[nodiscard]] result<void> flush() noexcept {
    if (!mounted_) {
      return reloco::unexpected(error::invalid_state);
    }
    return count_ == 0 ? result<void>() : checkpoint();
  }

private:
  static constexpr std::uint32_t none = 0xFFFFFFFFU;
  static constexpr std::uint32_t lost = 0x80000000U;  // in the number of a block: its data could not be read
  static constexpr std::uint32_t magic = 0x314B444EU; // "NDK1"
  static constexpr std::uint32_t low_water = 4;       // free blocks
  static constexpr std::size_t sum_at = 32;

  struct newest {
    std::uint32_t block{0};
    std::uint64_t sequence{0};
  };
  struct header {
    std::uint64_t sequence{0};
    std::uint32_t tail{0};
    std::uint32_t previous{0};
    std::uint32_t root{0};
  };

  [[nodiscard]] result<void> check(std::uint32_t block, std::size_t size) const noexcept {
    if (!mounted_) {
      return reloco::unexpected(error::invalid_state);
    }
    if (block >= layout_.capacity || size > layout_.page_size) {
      return reloco::unexpected(error::out_of_bounds);
    }
    return {};
  }

  // Reading.

  [[nodiscard]] result<void> read_page(std::uint32_t page, std::size_t at, reloco::span<std::byte> out) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const bool worn, pages_.read(page, at, out));
    if (worn && worn_ == none) {
      worn_ = first_of_group(page);
    }
    return {};
  }
  [[nodiscard]] std::uint32_t first_of_group(std::uint32_t page) const noexcept { return page - page % layout_.group; }
  /** @brief The word @p word of the entry for @p page: its block, then the other half of the disk for each bit. */
  [[nodiscard]] result<std::uint32_t> entry_word(std::uint32_t page, std::uint32_t word) noexcept {
    const std::uint32_t first = first_of_group(page);
    const std::size_t at = layout_.entry_at(page - first) + std::size_t{4} * word;
    if (first == group_at_ && !must_leave_ && page - first < count_) {
      return detail::load_le32(map_, at);
    }
    reloco::array<std::byte, 4> raw{};
    RELOCO_RETURN_IF_ERROR(read_page(first + layout_.group - 1, at, raw));
    return detail::load_le32(raw, 0);
  }
  [[nodiscard]] result<std::uint32_t> id_of(std::uint32_t page) noexcept { return entry_word(page, 0); }
  /** @brief The first of the highest @p depth bits in which two numbers differ, from @p from on. */
  [[nodiscard]] std::uint32_t differ_at(std::uint32_t a, std::uint32_t b, std::uint32_t from) const noexcept {
    while (from < layout_.depth && ((a ^ b) >> (layout_.depth - 1 - from) & 1U) == 0) {
      ++from;
    }
    return from;
  }
  /** @brief The page that has @p block; `none` if it was never written. */
  [[nodiscard]] result<std::uint32_t> find(std::uint32_t block) noexcept {
    std::uint32_t page = root_;
    std::uint32_t bit = 0;
    while (page != none) {
      RELOCO_RETURN_IF_ERROR(sane(page));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id, id_of(page));
      bit = differ_at(id, block, bit);
      if (bit == layout_.depth) {
        break;
      }
      RELOCO_ASSIGN_OR_RETURN(page, entry_word(page, 1 + bit));
      ++bit;
    }
    return page;
  }
  [[nodiscard]] result<void> sane(std::uint32_t page) const noexcept {
    if (page >= reloco::saturating_product(layout_.blocks, layout_.pages_per_block)) {
      return reloco::unexpected(error::bad_message);
    }
    return {};
  }

  // Writing. The pages of the current group are the first `count_` from `group_at_` on; `map_` tells about them.

  /** @brief Writes the entry for a new page of @p id at @p index: the way to it from the root. */
  [[nodiscard]] result<void> make_entry(std::uint32_t index, std::uint32_t id) noexcept {
    std::uint32_t page = root_;
    std::uint32_t bit = 0;
    const std::size_t at = layout_.entry_at(index);
    while (page != none && bit < layout_.depth) {
      RELOCO_RETURN_IF_ERROR(sane(page));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t other, id_of(page));
      const std::uint32_t to = differ_at(other, id, bit);
      for (; bit < to; ++bit) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t word, entry_word(page, 1 + bit));
        detail::store_le32(map_, at + 4 + std::size_t{4} * bit, word);
      }
      if (bit < layout_.depth) {
        detail::store_le32(map_, at + 4 + std::size_t{4} * bit, page);
        RELOCO_ASSIGN_OR_RETURN(page, entry_word(page, 1 + bit));
        ++bit;
      }
    }
    for (; bit < layout_.depth; ++bit) {
      detail::store_le32(map_, at + 4 + std::size_t{4} * bit, none);
    }
    detail::store_le32(map_, at, id);
    return {};
  }

  /** @brief Writes @p data as the newest of @p id, wherever the chip lets it. */
  [[nodiscard]] result<void> append(std::uint32_t id, reloco::span<const std::byte> data) noexcept {
    if (must_leave_) {
      RELOCO_RETURN_IF_ERROR(next_block());
    }
    for (;;) {
      RELOCO_RETURN_IF_ERROR(make_entry(count_, id));
      const std::uint32_t page = group_at_ + count_;
      if (pages_.program(page, data)) {
        ids_[count_] = id;
        sources_[count_] = page;
        ++count_;
        root_ = page;
        break;
      }
      RELOCO_RETURN_IF_ERROR(leave_failed());
    }
    return count_ + 1 == layout_.group ? checkpoint() : result<void>();
  }
  /** @brief Ends the group: from then on, it counts. */
  [[nodiscard]] result<void> checkpoint() noexcept {
    if (must_leave_) {
      RELOCO_RETURN_IF_ERROR(next_block());
    }
    for (;;) {
      make_header();
      const std::uint32_t page = group_at_ + layout_.group - 1;
      if (pages_.program(page, map_)) {
        ++sequence_;
        previous_ = page;
        break;
      }
      RELOCO_RETURN_IF_ERROR(leave_failed());
    }
    committed_root_ = root_;
    committed_tail_ = tail_;
    count_ = 0;
    group_at_ += layout_.group;
    must_leave_ = group_at_ % layout_.pages_per_block == 0;
    if (must_leave_) {
      group_at_ -= layout_.group; // it is still the block that `next_block` leaves
    }
    return {};
  }
  void make_header() noexcept {
    for (std::uint32_t i = count_; i + 1 < layout_.group; ++i) {
      detail::store_le32(map_, layout_.entry_at(i), none);
    }
    map_.first(layout::header_size).fill(std::byte{0});
    detail::store_le32(map_, 0, magic);
    map_[4] = static_cast<std::byte>(layout_.depth);
    map_[5] = static_cast<std::byte>(layout_.group);
    detail::store_le32(map_, 8, static_cast<std::uint32_t>(sequence_ & 0xFFFFFFFFU));
    detail::store_le32(map_, 12, static_cast<std::uint32_t>(sequence_ >> 32U));
    detail::store_le32(map_, 16, tail_);
    detail::store_le32(map_, 20, previous_);
    detail::store_le32(map_, 24, root_);
    detail::store_le32(map_, 28, layout_.capacity);
    detail::store_le32(map_, sum_at, sum_of(map_));
  }
  [[nodiscard]] static std::uint32_t sum_of(reloco::span<const std::byte> page) noexcept {
    // Without the sum itself.
    reloco::crc32 c;
    c.update(page.first(sum_at));
    c.update(page.subspan(layout::header_size));
    return c.value();
  }

  /** @brief Goes to the next good block, and erases it. */
  RELOCO_NOINLINE result<void> next_block() noexcept {
    std::uint32_t b = group_at_ / layout_.pages_per_block;
    for (;;) {
      b = b + 1 == layout_.blocks ? 0 : b + 1;
      if (b == committed_tail_) {
        return reloco::unexpected(error::no_space); // it still counts after a loss of power
      }
      RELOCO_ASSIGN_OR_RETURN(const bool bad, pages_.is_bad(b));
      if (bad) {
        continue;
      }
      free_ -= free_ != 0 ? 1U : 0U;
      if (!forget_suspect(b) && pages_.erase(b)) {
        break;
      }
      (void)pages_.mark_bad(b); // if that fails too, erasing it will fail the next time
    }
    group_at_ = b * layout_.pages_per_block;
    must_leave_ = false;
    return {};
  }

  /** @brief A page could not be programmed: starts the group again in another block. */
  [[nodiscard]] result<void> leave_failed() noexcept {
    auto r = start_again();
    if (!r) {
      mounted_ = false; // the group is in pieces; what was there after the last one still is
    }
    return r;
  }
  [[nodiscard]] result<void> start_again() noexcept {
    const std::uint32_t n = count_;
    for (;;) {
      suspect(group_at_ / layout_.pages_per_block);
      RELOCO_RETURN_IF_ERROR(next_block());
      count_ = 0;
      root_ = committed_root_;
      for (bool ok = true; ok && count_ < n;) {
        RELOCO_ASSIGN_OR_RETURN(ok, copy_again());
      }
      if (count_ == n) {
        break;
      }
    }
    for (std::uint32_t i = 0; i < n; ++i) {
      sources_[i] = group_at_ + i;
    }
    return {};
  }
  /** @brief The next page of the group, from where it was before; false if this block fails too. */
  [[nodiscard]] result<bool> copy_again() noexcept {
    std::uint32_t id = ids_[count_];
    if (auto ok = read_page(sources_[count_], 0, rescue_); !ok) {
      if (ok.error() != error::bad_message) {
        return reloco::unexpected(ok.error());
      }
      id |= lost;
    }
    RELOCO_RETURN_IF_ERROR(make_entry(count_, id));
    const std::uint32_t page = group_at_ + count_;
    if (!pages_.program(page, rescue_)) {
      return false;
    }
    ids_[count_] = id;
    ++count_;
    root_ = page;
    return true;
  }
  void suspect(std::uint32_t block) noexcept {
    for (std::uint32_t &s : suspects_) {
      if (s == none) {
        s = block;
        return;
      }
    } // else it fails again some day
  }
  /** @brief Whether @p block failed before; it holds nothing now. */
  [[nodiscard]] bool forget_suspect(std::uint32_t block) noexcept {
    for (std::uint32_t &s : suspects_) {
      if (s == block) {
        s = none;
        return true;
      }
    }
    return false;
  }

  // Making room: what still counts in the oldest block goes to the newest.

  [[nodiscard]] result<void> make_room() noexcept {
    if (worn_ != none) {
      const std::uint32_t group = worn_;
      worn_ = none;
      if (group != group_at_ || must_leave_) {
        // (If its map is damaged, that shows when its block is to be emptied.)
        if (auto ok = move_group(group); !ok && (ok.error() != error::bad_message || !mounted_)) {
          return ok;
        }
      }
    }
    for (std::uint32_t tries = 0; free_ < low_water; ++tries) {
      if (tries == 2 * layout_.blocks || tail_ == group_at_ / layout_.pages_per_block) {
        return reloco::unexpected(error::no_space);
      }
      RELOCO_ASSIGN_OR_RETURN(const bool bad, pages_.is_bad(tail_));
      if (!bad) {
        for (std::uint32_t at = 0; at < layout_.pages_per_block; at += layout_.group) {
          RELOCO_RETURN_IF_ERROR(move_group(tail_ * layout_.pages_per_block + at));
        }
        ++free_;
      }
      tail_ = tail_ + 1 == layout_.blocks ? 0 : tail_ + 1;
    }
    return {};
  }
  /** @brief Writes anew what still counts of the group at @p first. */
  [[nodiscard]] result<void> move_group(std::uint32_t first) noexcept {
    for (std::uint32_t i = 0; i + 1 < layout_.group; ++i) {
      const std::uint32_t page = first + i;
      const auto id = id_of(page);
      if (!id) {
        if (id.error() != error::bad_message) {
          return reloco::unexpected(id.error());
        }
        return without_map(first);
      }
      const std::uint32_t block = *id & ~lost;
      if (*id == none || block >= layout_.capacity) {
        continue;
      }
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, find(block));
      if (now != page) {
        continue;
      }
      std::uint32_t to = *id;
      if (auto ok = read_page(page, 0, copy_); !ok) {
        if (ok.error() != error::bad_message) {
          return ok;
        }
        to |= lost;
      }
      RELOCO_RETURN_IF_ERROR(append(to, copy_));
    }
    return {};
  }
  /** @brief The map of a group cannot be read: is anything of it needed? */
  RELOCO_NOINLINE result<void> without_map(std::uint32_t first) noexcept {
    // Most likely power was lost while it was written, and nothing knows of it.
    RELOCO_ASSIGN_OR_RETURN(const bool counted, was_finished(first));
    if (counted) {
      // Then finding everything else must not need it. This takes long, but happens hardly ever.
      for (std::uint32_t b = 0; b < layout_.capacity; ++b) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t at, find(b));
        if (at != none && first_of_group(at) == first) {
          return reloco::unexpected(error::bad_message);
        }
      }
    }
    return {};
  }
  /** @brief Whether some later group says that the one at @p first came before it. */
  RELOCO_NOINLINE result<bool> was_finished(std::uint32_t first) noexcept {
    const std::uint32_t last = first + layout_.group - 1;
    if (previous_ == last) {
      return true;
    }
    if ((last + 1) % layout_.pages_per_block != 0) { // the next one in the block, or the first of the next block
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<header> h, try_header(last + layout_.group));
      if (h.has_value()) {
        return h->previous == last;
      }
    }
    std::uint32_t block = first / layout_.pages_per_block;
    for (std::uint32_t i = 0; i < layout_.blocks; ++i) {
      block = block + 1 == layout_.blocks ? 0 : block + 1;
      RELOCO_ASSIGN_OR_RETURN(const bool bad, pages_.is_bad(block));
      if (bad) {
        continue; // it may still have something old
      }
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<header> h,
                              try_header(block * layout_.pages_per_block + layout_.group - 1));
      if (h.has_value()) {
        return h->previous == last;
      }
    }
    return false;
  }

  // Mounting.

  /** @brief What @p page says if it is the end of a group. */
  [[nodiscard]] result<reloco::optional<header>> try_header(std::uint32_t page) noexcept {
    using maybe = reloco::optional<header>;
    reloco::array<std::byte, layout::header_size> raw{};
    if (auto ok = read_page(page, 0, raw); !ok) {
      return ok.error() == error::bad_message ? result<maybe>(maybe()) : reloco::unexpected(ok.error());
    }
    if (detail::load_le32(raw, 0) != magic) {
      return maybe();
    }
    if (std::to_integer<std::uint32_t>(raw[4]) != layout_.depth ||
        std::to_integer<std::uint32_t>(raw[5]) != layout_.group || detail::load_le32(raw, 28) != layout_.capacity) {
      return reloco::unexpected(error::invalid_argument);
    }
    return maybe(header{std::uint64_t{detail::load_le32(raw, 12)} << 32U | detail::load_le32(raw, 8),
                        detail::load_le32(raw, 16), detail::load_le32(raw, 20), detail::load_le32(raw, 24)});
  }
  /** @brief The block with the newest first group that is older than @p below. */
  [[nodiscard]] result<reloco::optional<newest>> find_newest(std::uint64_t below) noexcept {
    reloco::optional<newest> out;
    for (std::uint32_t b = 0; b < layout_.blocks; ++b) {
      RELOCO_ASSIGN_OR_RETURN(const bool bad, pages_.is_bad(b));
      if (bad) {
        continue;
      }
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<header> h,
                              try_header(b * layout_.pages_per_block + layout_.group - 1));
      if (h.has_value() && h->sequence < below && (!out.has_value() || h->sequence > out->sequence)) {
        out = newest{b, h->sequence};
      }
    }
    return out;
  }
  /** @brief Goes on from the last whole group in the block of @p n; false if there is none. */
  [[nodiscard]] result<bool> take_over(const newest &n) noexcept {
    const std::uint32_t first = n.block * layout_.pages_per_block;
    reloco::optional<header> best;
    for (std::uint32_t at = layout_.group - 1; at < layout_.pages_per_block; at += layout_.group) {
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<header> h, try_header(first + at));
      if (!h.has_value() || (best.has_value() && h->sequence != best->sequence + 1)) {
        break;
      }
      if (auto ok = read_page(first + at, 0, map_); !ok) {
        if (ok.error() != error::bad_message) {
          return reloco::unexpected(ok.error());
        }
        break;
      }
      if (detail::load_le32(map_, sum_at) != sum_of(map_)) {
        break;
      }
      best = *h;
      previous_ = first + at;
    }
    if (!best.has_value() || best->tail >= layout_.blocks) {
      return false;
    }
    sequence_ = best->sequence + 1;
    tail_ = best->tail;
    committed_tail_ = best->tail;
    root_ = best->root;
    committed_root_ = best->root;
    count_ = 0;
    // What follows in the block may have been half written, which cannot be told for sure: leave it.
    group_at_ = previous_ - (layout_.group - 1);
    must_leave_ = true;
    worn_ = group_at_; // power may have been lost just as it was finished, and it may not stay readable: write it anew
    suspects_.fill(none);
    free_ = 0;
    for (std::uint32_t b = n.block + 1 == layout_.blocks ? 0 : n.block + 1; b != tail_ && b != n.block;
         b = b + 1 == layout_.blocks ? 0 : b + 1) {
      RELOCO_ASSIGN_OR_RETURN(const bool bad, pages_.is_bad(b));
      free_ += bad ? 0U : 1U;
    }
    return true;
  }

  Pages &pages_;
  layout layout_;
  reloco::span<std::byte> map_;    // the last page of the current group
  reloco::span<std::byte> copy_;   // what is moved to make room
  reloco::span<std::byte> rescue_; // what is moved out of a block that failed
  bool mounted_{false};
  bool must_leave_{true}; // the block is full, or not to be trusted
  std::uint32_t group_at_{0};
  std::uint32_t count_{0};
  std::uint32_t root_{none};
  std::uint32_t committed_root_{none}; // as of the last group
  std::uint64_t sequence_{0};
  std::uint32_t previous_{none};
  std::uint32_t tail_{0}; // the oldest block that counts
  std::uint32_t committed_tail_{0};
  std::uint32_t free_{0};
  std::uint32_t worn_{none}; // a group that should be written anew
  std::uint32_t last_{0};
  reloco::array<std::uint32_t, 4> suspects_{none, none, none, none};
  reloco::array<std::uint32_t, layout::max_group> ids_{};     // of the pages in the current group
  reloco::array<std::uint32_t, layout::max_group> sources_{}; // where they are
};

template <typename Pages> struct block_device_traits<nand_disk<Pages>> {
  static std::size_t block_size(nand_disk<Pages> &d) noexcept { return d.block_size(); }
  static std::uint64_t block_count(nand_disk<Pages> &d) noexcept { return d.block_count(); }
  static reloco::result<void> try_read_blocks(nand_disk<Pages> &d, std::uint64_t lba,
                                              reloco::span<std::byte> out) noexcept {
    for (std::size_t at = 0; at < out.size(); at += d.block_size()) {
      RELOCO_RETURN_IF_ERROR(d.read(static_cast<std::uint32_t>(lba), out.subspan(at, d.block_size())));
      ++lba;
    }
    return {};
  }
  static reloco::result<void> try_write_blocks(nand_disk<Pages> &d, std::uint64_t lba,
                                               reloco::span<const std::byte> data) noexcept {
    for (std::size_t at = 0; at < data.size(); at += d.block_size()) {
      RELOCO_RETURN_IF_ERROR(d.write(static_cast<std::uint32_t>(lba), data.subspan(at, d.block_size())));
      ++lba;
    }
    return {};
  }
  static reloco::result<void> try_flush(nand_disk<Pages> &d) noexcept { return d.flush(); }
};

} // namespace structo::hw
