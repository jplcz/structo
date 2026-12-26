// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file linear_memory_segment_map.hpp
 * @brief `structo::linear_memory_segment_map<Page, Tag, ...>`: the table-free sibling of
 * `memory_segment_map`. It keeps the segments sorted by first page frame and finds a page by scanning them,
 * so it has **no granularity restriction** (segments may be a single page, may touch each other and may start
 * anywhere) and **no lookup table to size** (storage is one `segment` per segment, nothing else).
 *
 * ## When to use which map
 *
 * | You have ...                                                   | Use                                  |
 * |----------------------------------------------------------------|--------------------------------------|
 * | few segments (up to ~16-32), any alignment, e.g. firmware RAM  | `linear_memory_segment_map`          |
 * | hot-plug blocks of 1 MiB or less in large numbers              | `linear_memory_segment_map` (a handful of blocks)
 * or `memory_segment_map` with a small `SectionShift` and *one segment per section* | | many large, section-aligned
 * segments and a hot lookup path     | `memory_segment_map` (O(1) lookup)   |
 *
 * `memory_segment_map` pays for its O(1) lookup with a flat table of one entry per `2^SectionShift` pages
 * between the lowest and highest segment, and with the rule that a section belongs to one segment only. At 1 MiB
 * sections (`SectionShift = 8` for 4 KiB pages) 1 TiB of address space needs 1 Mi entries (2 MiB at
 * 16-bit indices); at the default 128 MiB sections the same span needs 16 KiB but segments must be
 * 128 MiB-separated. The linear map avoids that trade-off: lookup cost is O(segments) instead, which is
 * cheap while the segment count is small, and it is the natural choice for early boot, hypervisor guest RAM
 * layouts and tests.
 *
 * ## Same model as `memory_segment_map`
 *
 * The API is a drop-in duck-type of `memory_segment_map` (`find`, `find_page`, `pfn_of`, `segment_at`, `page_at`,
 * `tag_at`, `check_insert`, `check_remove`, `commit`, `generation`), so code templated on the map type works with
 * either:
 *
 *  - A snapshot is **immutable**. Changing it builds a *new* snapshot in caller-supplied storage; readers of
 *    the old one are undisturbed and the old storage is retired when they are done.
 *  - Mutation is **two-phase**: `check_insert()` / `check_remove()` validate against the current snapshot and
 *    return a `change`; `commit()` writes the new snapshot. A `change` is bound to the generation it was
 *    checked against, committing it to a newer snapshot fails with `try_again`.
 *  - Segments are non-overlapping; adjacent segments are fine.
 *
 * @code
 * using namespace structo;
 *
 * struct page { std::uint32_t flags; };   // the kernel's page descriptor
 * struct numa_tag { std::uint8_t node; }; // caller-defined data attached to every segment
 *
 * // Up to 8 segments, inline storage (no table, so no section count to choose).
 * using map_t = fixed_linear_memory_segment_map<page, numa_tag, 8>;
 *
 * reloco::array<page, 256> pages_a;  // descriptors for 1 MiB of RAM at 4 KiB pages
 * reloco::array<page, 256> pages_b;  // the next 1 MiB, directly adjacent (not possible with section tables)
 *
 * map_t current; // empty snapshot
 *
 * // A segment: first page frame number, page count, tag, and the descriptor array (size == count).
 * map_t::segment a{map_t::pfn_type{0x100}, pages_a.size(), numa_tag{0}, pages_a.as_span()};
 * map_t::segment b{map_t::pfn_type{0x200}, pages_b.size(), numa_tag{1}, pages_b.as_span()};
 *
 * // Phase 1: validate (no overlap, fits). Cheap; no lock needed.
 * auto c1 = current.check_insert(a);
 * if (!c1) return;               // e.g. error::already_exists for an overlap
 * // Phase 2: build the new snapshot. 'current' stays valid for its readers.
 * auto s1 = current.commit(*c1);
 * auto c2 = s1->check_insert(b);
 * auto s2 = s1->commit(*c2);
 *
 * // Hot path: physical address -> descriptor. 'hit' = segment index + page index inside it.
 * auto hit = s2->find(map_t::phys_type{0x20'4000});
 * if (hit) {
 *   page &p = s2->page_at(*hit);              // the descriptor
 *   const numa_tag &t = s2->tag_at(*hit);     // the segment's tag (node 1 here)
 *   (void)p; (void)t;
 * }
 * @endcode
 *
 * ## Use cases
 *
 *  - **Boot-time RAM layout**: one segment per firmware memory-map RAM range, however oddly aligned.
 *  - **Memory ballooning / fine-grained hot-plug** with a small number of live blocks: insert and remove
 *    1 MiB blocks without sizing a table for the whole physical span.
 *  - **Tests and tools** that need the `memory_segment_map` API without choosing `SectionShift`.
 *
 * See docs/memory_segment_maps.md for the full guide.
 */

#include <structo/pfn_translator.hpp>
#include <structo/phys_addr.hpp>
#include <structo/phys_page.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/ptr.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <type_traits>

namespace structo {

/**
 * @tparam Page        Page descriptor type (`struct page`).
 * @tparam Tag         Trivially copyable value attached to every segment (e.g. NUMA node, memory type).
 * @tparam PageTraits  Page size traits.
 * @tparam SpaceTag    Physical address space.
 *
 * A non-owning view over a sorted segment array (hence `RELOCO_POINTER`): copying it copies the view, not the
 * segments. Obtain one from `fixed_linear_memory_segment_map::view()`, `attach()` or `commit()`.
 */
template <typename Page, typename Tag, typename PageTraits = page_4k, typename SpaceTag = default_phys_space>
class RELOCO_POINTER linear_memory_segment_map {
  static_assert(std::is_trivially_copyable_v<Tag>, "segment tags are copied by value");

public:
  using pfn_type = phys_pfn<SpaceTag, PageTraits, std::uint64_t>;
  using phys_type = phys_addr<void, SpaceTag, std::uint64_t>;

  /** One physical memory segment. */
  struct RELOCO_POINTER segment {
    pfn_type first{};            //!< First page frame of the segment.
    std::uint64_t page_count{0}; //!< Number of pages; must equal `pages.size()`.
    Tag tag{};                   //!< Caller-defined value.
    reloco::span<Page> pages;    //!< Page descriptors, one per page.

    [[nodiscard]] constexpr std::uint64_t first_value() const noexcept { return first.value; }
    [[nodiscard]] constexpr std::uint64_t end_value() const noexcept { return first.value + page_count; }
  };

  /** Result of `find`: which segment, and the page index inside it. */
  struct hit {
    std::size_t segment_index{0};
    std::size_t page_index{0};
  };

  /** Caller-provided storage for a new snapshot. Must not alias the snapshot being changed. */
  struct RELOCO_POINTER storage {
    reloco::span<segment> segments;
  };

  /** Validated, not yet applied insertion or removal; see `commit`. */
  class RELOCO_POINTER change {
  public:
    /** Segment slots the new snapshot needs. */
    [[nodiscard]] constexpr std::size_t segment_count() const noexcept { return new_count_; }
    /** Always 0: there is no lookup table (kept so code written for `memory_segment_map` compiles). */
    [[nodiscard]] constexpr std::size_t table_entries() const noexcept { return 0; }

  private:
    friend class linear_memory_segment_map;
    bool insert_{true};
    std::size_t index_{0}; // insert position, or index of the removed segment
    segment seg_{};
    std::size_t new_count_{0};
    std::uint64_t generation_{0};
  };

  constexpr linear_memory_segment_map() noexcept = default;

  /**
   * Wraps an already-built sorted segment array. The array must come from a previous `commit` (or be sorted by
   * first page frame and non-overlapping).
   */
  [[nodiscard]] static constexpr linear_memory_segment_map
  attach(reloco::span<const segment> segments RELOCO_LIFETIMEBOUND, std::uint64_t generation) noexcept {
    linear_memory_segment_map m;
    m.segments_ = segments;
    m.generation_ = generation;
    return m;
  }

  [[nodiscard]] constexpr std::size_t size() const noexcept { return segments_.size(); }
  [[nodiscard]] constexpr bool empty() const noexcept { return segments_.empty(); }
  [[nodiscard]] constexpr std::uint64_t generation() const noexcept { return generation_; }
  [[nodiscard]] constexpr reloco::span<const segment> segments() const noexcept { return segments_; }
  /** Always 0: there is no lookup table. */
  [[nodiscard]] constexpr std::size_t table_entries() const noexcept { return 0; }

  /** O(segments): segment and page index containing `pfn`, if memory is present there. Stops at the first
   * segment that starts above `pfn` (the array is sorted). */
  [[nodiscard]] constexpr reloco::optional<hit> find(pfn_type pfn) const noexcept {
    if (pfn.is_null()) {
      return reloco::nullopt;
    }
    for (std::size_t i = 0; i < segments_.size(); ++i) {
      const segment &s = segments_[i];
      if (pfn.value < s.first_value()) {
        break;
      }
      if (pfn.value < s.end_value()) {
        return hit{i, static_cast<std::size_t>(pfn.value - s.first_value())};
      }
    }
    return reloco::nullopt;
  }

  [[nodiscard]] constexpr reloco::optional<hit> find(phys_type addr) const noexcept {
    if (addr.is_null()) {
      return reloco::nullopt;
    }
    return find(pfn_type::from_addr(addr));
  }

  // Pointer comparison between descriptor arrays; see unsafe_index_in.
  /** Reverse lookup: which segment/page index holds this descriptor (O(segments), address comparison). */
  [[nodiscard]] reloco::optional<hit> find_page(const Page &page) const noexcept { return find_address(&page); }

  /** Reverse lookup by address alone: @p page is compared, never read (Rust's `ptr as usize`). */
  [[nodiscard]] reloco::optional<hit> find_address(const Page *page) const noexcept {
    for (std::size_t i = 0; i < segments_.size(); ++i) {
      if (const auto idx = unsafe_index_in(segments_[i].pages, page)) {
        return hit{i, *idx};
      }
    }
    return reloco::nullopt;
  }

  /** Page frame number of a lookup result. */
  [[nodiscard]] constexpr pfn_type pfn_of(const hit &h) const noexcept {
    return pfn_type{segments_[h.segment_index].first_value() + h.page_index};
  }

  [[nodiscard]] constexpr const segment &segment_at(const hit &h) const & noexcept {
    return segments_[h.segment_index];
  }
  // The descriptors live in caller-provided storage (`segment::pages` is a span), not in this view.
  [[nodiscard]] constexpr Page &page_at(const hit &h) const & noexcept {
    return segments_[h.segment_index].pages[h.page_index];
  }
  [[nodiscard]] constexpr const Tag &tag_at(const hit &h) const & noexcept { return segments_[h.segment_index].tag; }

  /** Phase 1 of insertion: validates `seg` against this snapshot without modifying anything. */
  [[nodiscard]] reloco::result<change> check_insert(const segment &seg) const noexcept {
    if (seg.first.is_null() || seg.page_count == 0 || seg.pages.size() != seg.page_count) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    if (seg.first.value > std::numeric_limits<std::uint64_t>::max() - seg.page_count) {
      return reloco::unexpected(reloco::error::integer_overflow);
    }
    std::size_t pos = segments_.size();
    for (std::size_t i = 0; i < segments_.size(); ++i) {
      const segment &o = segments_[i];
      if (seg.first_value() < o.end_value() && o.first_value() < seg.end_value()) {
        return reloco::unexpected(reloco::error::already_exists); // overlaps an existing segment
      }
      if (pos == segments_.size() && o.first_value() > seg.first_value()) {
        pos = i;
      }
    }
    change c;
    c.insert_ = true;
    c.index_ = pos;
    c.seg_ = seg;
    c.new_count_ = segments_.size() + 1;
    c.generation_ = generation_;
    return c;
  }

  /** Phase 1 of removal: `first` must be the first page frame of an existing segment. */
  [[nodiscard]] reloco::result<change> check_remove(pfn_type first) const noexcept {
    for (std::size_t i = 0; i < segments_.size(); ++i) {
      if (segments_[i].first == first) {
        change c;
        c.insert_ = false;
        c.index_ = i;
        c.new_count_ = segments_.size() - 1;
        c.generation_ = generation_;
        return c;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /**
   * Phase 2: builds the new snapshot into `dest` (`dest.segments` needs at least `change.segment_count()`
   * elements and must not alias this snapshot's storage) and returns it. Fails with `try_again` when this
   * snapshot is not the one the change was checked against.
   */
  [[nodiscard]] reloco::result<linear_memory_segment_map> commit(const change &c, const storage &dest) const noexcept {
    if (c.generation_ != generation_) {
      return reloco::unexpected(reloco::error::try_again);
    }
    if (dest.segments.size() < c.new_count_) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    std::size_t out = 0;
    for (std::size_t i = 0; i < segments_.size(); ++i) {
      if (c.insert_ && i == c.index_) {
        dest.segments[out++] = c.seg_;
      }
      if (!c.insert_ && i == c.index_) {
        continue;
      }
      dest.segments[out++] = segments_[i];
    }
    if (c.insert_ && c.index_ == segments_.size()) {
      dest.segments[out++] = c.seg_;
    }
    linear_memory_segment_map next;
    next.segments_ = reloco::span<const segment>(dest.segments.data(), out);
    next.generation_ = generation_ + 1;
    return next;
  }

private:
  // Descriptors of different segments are unrelated objects, so the containment test uses std::less (a total
  // order on pointers) and the index is the element distance inside the one array that contains `page`.
  [[nodiscard]] static reloco::optional<std::size_t> unsafe_index_in(const reloco::span<Page> &arr,
                                                                     const Page *page) noexcept {
    const std::less<const Page *> before;
    const Page *const first = arr.data();
    const Page *const last = first + arr.size();
    if (before(page, first) || !before(page, last)) {
      return reloco::nullopt;
    }
    // Integer distance of the addresses (Rust's `(page.addr() - first.addr()) / size_of::<Page>()`): nothing read.
    return static_cast<std::size_t>((reloco::ptr::expose_provenance(page) - reloco::ptr::expose_provenance(first)) /
                                    sizeof(Page));
  }

  reloco::span<const segment> segments_;
  std::uint64_t generation_{0};
};

/**
 * @brief `linear_memory_segment_map` that owns inline storage for up to `MaxSegments` segments. `commit` returns a
 * new, independent object (copy-on-write); the old one stays valid. See the file comment for an example.
 */
template <typename Page, typename Tag, std::size_t MaxSegments, typename PageTraits = page_4k,
          typename SpaceTag = default_phys_space>
class fixed_linear_memory_segment_map {
public:
  using map_type = linear_memory_segment_map<Page, Tag, PageTraits, SpaceTag>;
  using segment = typename map_type::segment;
  using hit = typename map_type::hit;
  using change = typename map_type::change;
  using pfn_type = typename map_type::pfn_type;
  using phys_type = typename map_type::phys_type;

  fixed_linear_memory_segment_map() noexcept = default;

  /** Read-only snapshot over this object's storage (invalidated by moving/destroying the object). */
  [[nodiscard]] map_type view() const noexcept {
    return map_type::attach(reloco::span<const segment>(segments_.data(), count_), generation_);
  }

  [[nodiscard]] std::size_t size() const noexcept { return count_; }
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
  [[nodiscard]] reloco::optional<hit> find(pfn_type pfn) const noexcept { return view().find(pfn); }
  [[nodiscard]] reloco::optional<hit> find(phys_type addr) const noexcept { return view().find(addr); }
  [[nodiscard]] const segment &segment_at(const hit &h) const & noexcept RELOCO_LIFETIMEBOUND {
    return segments_[h.segment_index];
  }
  [[nodiscard]] const segment &segment_at(const hit &h) const && = delete;
  // The descriptors live in caller-provided storage (`segment::pages` is a span), not in this object.
  // NOLINTNEXTLINE(reloco-lifetime-annotations)
  [[nodiscard]] Page &page_at(const hit &h) const & noexcept { return segments_[h.segment_index].pages[h.page_index]; }
  [[nodiscard]] Page &page_at(const hit &h) const && = delete;
  [[nodiscard]] const Tag &tag_at(const hit &h) const & noexcept RELOCO_LIFETIMEBOUND {
    return segments_[h.segment_index].tag;
  }
  [[nodiscard]] const Tag &tag_at(const hit &h) const && = delete;
  [[nodiscard]] reloco::optional<hit> find_page(const Page &page) const noexcept { return view().find_page(page); }
  [[nodiscard]] reloco::optional<hit> find_address(const Page *page) const noexcept {
    return view().find_address(page);
  }
  [[nodiscard]] pfn_type pfn_of(const hit &h) const noexcept { return view().pfn_of(h); }

  [[nodiscard]] reloco::result<change> check_insert(const segment &seg) const noexcept {
    auto c = view().check_insert(seg);
    if (c && c->segment_count() > MaxSegments) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    return c;
  }
  [[nodiscard]] reloco::result<change> check_remove(pfn_type first) const noexcept {
    return view().check_remove(first);
  }

  /** Builds the changed snapshot as a new object; `*this` is untouched. */
  [[nodiscard]] reloco::result<fixed_linear_memory_segment_map> commit(const change &c) const noexcept {
    fixed_linear_memory_segment_map next;
    auto r = view().commit(c, typename map_type::storage{reloco::span<segment>(next.segments_.data(), MaxSegments)});
    if (!r) {
      return reloco::unexpected(r.error());
    }
    next.count_ = r->size();
    next.generation_ = r->generation();
    return next;
  }

private:
  reloco::array<segment, MaxSegments> segments_{};
  std::size_t count_{0};
  std::uint64_t generation_{0};
};

} // namespace structo
