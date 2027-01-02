// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file test_memory.cpp
 * @brief Tests of structures that a kernel keeps its memory with, in a random order of calls and beside a simple model.
 * They run in programs, too; here with the compiler, the word size and the atomics of each target.
 */

#include <reloco/array.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/test.hpp>
#include <reloco/test_faults.hpp>
#include <reloco/test_random.hpp>
#include <reloco/vector.hpp>

#include <structo/buddy_allocator.hpp>
#include <structo/fixed_bitmap.hpp>
#include <structo/phys_page.hpp>

#include "../../tests/test_global.hpp"

#include <cstddef>
#include <cstdint>

namespace {

using reloco::property::source;
using reloco::test::context;

// ---- bitmaps ----

/** A bitmap of some words and a part of one, and the same bits as a list of bool. */
struct bitmap_and_model {
  static constexpr std::size_t size = 150;

  void set(const context &, source &any) noexcept {
    const auto at = static_cast<std::size_t>(any.up_to(size - 1));
    real.set(at);
    model[at] = true;
  }
  void clear(const context &, source &any) noexcept {
    const auto at = static_cast<std::size_t>(any.up_to(size - 1));
    real.clear(at);
    model[at] = false;
  }
  void set_range(const context &, source &any) noexcept {
    const auto begin = static_cast<std::size_t>(any.up_to(size));
    const auto count = static_cast<std::size_t>(any.up_to(size - begin));
    if (count == 0)
      return;
    real.set_range(begin, begin + (count - 1)); // with its end
    for (bool &bit : model.as_span().subspan(begin, count))
      bit = true;
  }
  /** Takes the lowest clear bit, as an allocator of numbers does. */
  void take(const context &t) noexcept {
    const auto expected = first_clear();
    RELOCO_CHECK_EQ(real.find_and_set(), expected);
    if (expected.has_value())
      model[*expected] = true;
  }
  void check(const context &t) const noexcept {
    std::size_t set = 0;
    for (std::size_t i = 0; i < size; ++i) {
      RELOCO_REQUIRE_EQ(real.test(i), model[i], "bit", i);
      set += model[i] ? 1 : 0;
    }
    RELOCO_CHECK_EQ(real.count(), set);
    RELOCO_CHECK_EQ(real.lowest_clear(), first_clear());
  }

  [[nodiscard]] reloco::optional<std::size_t> first_clear() const noexcept {
    for (std::size_t i = 0; i < size; ++i) {
      if (!model[i])
        return i;
    }
    return {};
  }

  structo::fixed_bitmap<size> real;
  reloco::array<bool, size> model{};
};
RELOCO_TEST_STEPS(bitmap_and_model, bitmap, is_like_a_list, 200, &bitmap_and_model::set, &bitmap_and_model::clear,
                  &bitmap_and_model::take, &bitmap_and_model::set_range);

// ---- pages ----

inline constexpr std::size_t page_count = 64;
inline constexpr std::size_t largest_order = 6; // all of them

/** What a kernel knows about a page. */
struct page_info {
  struct {
    page_info *next{nullptr};
    page_info **prev{nullptr};
  } link;
  std::uint16_t order{0};
  bool free{false};
};
/** The pages, which need no memory of their own, as only their numbers matter. */
const test_global<reloco::array<page_info, page_count>> pages;

struct page_traits : structo::os_traits_base<page_traits, page_info *> {
  using os_page_type = page_info *;
  static os_page_type null_page() noexcept { return nullptr; }
  static bool is_null(os_page_type p) noexcept { return p == nullptr; }
  static std::uint64_t to_pfn(os_page_type p) noexcept {
    RELOCO_UNSAFE("p points into the array") { return static_cast<std::uint64_t>(p - pages.get().data()); }
  }
  static reloco::result<os_page_type> from_pfn(std::uint64_t pfn) noexcept {
    if (pfn >= page_count)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_UNSAFE("the number is that of a page of the array, which one test at a time uses") {
      return &pages.get()[static_cast<std::size_t>(pfn)];
    }
  }
  static bool is_same_zone(os_page_type, os_page_type) noexcept { return true; }
  static std::uint16_t buddy_order(os_page_type p) noexcept {
    RELOCO_UNSAFE("p points into the array") { return p->order; }
  }
  static void set_buddy_order(os_page_type p, std::uint16_t order) noexcept {
    RELOCO_UNSAFE("p points into the array") { p->order = order; }
  }
  static bool is_buddy_free(os_page_type p) noexcept {
    RELOCO_UNSAFE("p points into the array") { return p->free; }
  }
  static void set_buddy_free(os_page_type p, bool free) noexcept {
    RELOCO_UNSAFE("p points into the array") { p->free = free; }
  }
};
using page = structo::page_view<structo::page_4k, page_traits>;
page page_at(std::size_t number) noexcept { return page::from_os_page(page_traits::from_pfn(number).value()); }
using page_allocator =
    structo::buddy_allocator<structo::tailq_free_list<page_info, &page_info::link>, page, largest_order>;

/** An allocator of pages, and which ones it has given. */
struct pages_and_model {
  pages_and_model() noexcept {
    RELOCO_UNSAFE("one test at a time uses the array") {
      for (page_info &p : pages.get())
        p = page_info{};
    }
    RELOCO_UNSAFE("the pages were not given yet") { real.free_n(page_at(0), page_count); }
  }

  struct block {
    std::size_t first;
    std::size_t order;
  };

  void take(const context &t, source &any) noexcept {
    const auto order = static_cast<std::size_t>(any.up_to(largest_order));
    const auto got = real.allocate(order);
    if (!got) {
      RELOCO_CHECK_ERROR(got, reloco::error::allocation_failed);
      return;
    }
    const auto first = static_cast<std::size_t>(got->pfn());
    const std::size_t size = std::size_t{1} << order;
    RELOCO_CHECK_EQ(first % size, 0u, "a block begins at a multiple of its size");
    RELOCO_REQUIRE(first < page_count && size <= page_count - first);
    for (bool &is_given : given.as_span().subspan(first, size)) {
      RELOCO_CHECK(!is_given, "a page was given twice");
      is_given = true;
    }
    for (reloco::optional<block> &slot : blocks) {
      if (!slot.has_value()) {
        slot = block{first, order};
        return;
      }
    }
  }
  void give_back(const context &, source &any) noexcept {
    reloco::optional<block> &slot = blocks[static_cast<std::size_t>(any.up_to(blocks.size() - 1))];
    if (!slot.has_value())
      return;
    for (bool &is_given : given.as_span().subspan(slot->first, std::size_t{1} << slot->order))
      is_given = false;
    RELOCO_UNSAFE("the block was given, with this order") { real.free(page_at(slot->first), slot->order); }
    slot.reset();
  }
  /** With all pages back there is one block again. */
  void give_all_back(const context &t) noexcept {
    for (reloco::optional<block> &slot : blocks) {
      if (slot.has_value()) {
        RELOCO_UNSAFE("the block was given, with this order") { real.free(page_at(slot->first), slot->order); }
        slot.reset();
      }
    }
    given = {};
    const auto all = real.allocate(largest_order);
    RELOCO_REQUIRE_OK(all);
    RELOCO_UNSAFE("it was given just now") { real.free(*all, largest_order); }
  }
  void check(const context &t) const noexcept {
    std::size_t left = page_count;
    for (const bool is_given : given)
      left -= is_given ? 1 : 0;
    RELOCO_CHECK_EQ(real.free_count(), left);
  }

  page_allocator real{};
  reloco::array<bool, page_count> given{};
  reloco::array<reloco::optional<block>, page_count> blocks{};
};
RELOCO_TEST_STEPS(pages_and_model, buddy_allocator, gives_each_page_once, 300, &pages_and_model::take,
                  &pages_and_model::give_back, &pages_and_model::give_all_back);

// ---- without memory ----

/** Each allocation fails once, as on a computer. */
RELOCO_TEST_EVERY_FAULT(vector, grows_or_stays) {
  reloco::vector<int> v(t.allocator());
  RELOCO_FAULT_EXPECT(v.try_push_back(1));
  const auto more = v.try_reserve(100);
  RELOCO_CHECK_EQ(v.size(), 1u);
  RELOCO_CHECK_EQ(v[0], 1);
  RELOCO_FAULT_EXPECT(more);
  RELOCO_CHECK_GE(v.capacity(), 100u);
}

} // namespace
