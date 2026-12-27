// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "test_cell.hpp"
#include <reloco/lifetime.hpp>
#include <structo/linear_memory_segment_map.hpp>

#include <reloco/array.hpp>

#include <cstdint>

namespace {

using namespace structo;
using reloco::error;

struct page {
  std::uint32_t flags{0};
};
struct node_tag {
  std::uint8_t node{0};
};

using map_t = fixed_linear_memory_segment_map<page, node_tag, 4>;
using pfn_t = map_t::pfn_type;

class RELOCO_OWNER LinearMemorySegmentMap : public ::testing::Test {
protected:
  const test_cell<reloco::array<reloco::array<page, 256>, 8>> pool_{};

  map_t::segment make(std::size_t slot, std::uint64_t first, std::uint64_t count,
                      std::uint8_t node) const RELOCO_LIFETIMEBOUND {
    auto &arr = (*pool_)[slot];
    return map_t::segment{pfn_t{first}, count, node_tag{node},
                          reloco::span<page>(arr.data(), static_cast<std::size_t>(count))};
  }

  map_t add(const map_t &m, const map_t::segment &s) const {
    auto c = m.check_insert(s);
    EXPECT_TRUE(c.has_value());
    auto r = m.commit(*c);
    EXPECT_TRUE(r.has_value());
    return *r;
  }
};

TEST_F(LinearMemorySegmentMap, EmptyFindsNothing) {
  const map_t m;
  EXPECT_FALSE(m.find(pfn_t{5}).has_value());
  EXPECT_EQ(m.size(), 0u);
}

TEST_F(LinearMemorySegmentMap, AdjacentSingleAndOneMibSegmentsLookUp) {
  // 1 MiB = 256 pages at 4 KiB; the second segment starts right where the first ends, the third is one page.
  map_t m = add(map_t{}, make(0, 0x100, 256, 0));
  m = add(m, make(1, 0x200, 256, 1));
  m = add(m, make(2, 0x1000, 1, 2));
  ASSERT_EQ(m.size(), 3u);

  const auto a = m.find(pfn_t{0x1ff});
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(m.tag_at(*a).node, 0);
  EXPECT_EQ(a->page_index, 0xffu);
  const auto b = m.find(pfn_t{0x200});
  ASSERT_TRUE(b.has_value());
  EXPECT_EQ(m.tag_at(*b).node, 1);
  EXPECT_EQ(b->page_index, 0u);
  EXPECT_TRUE(m.find(pfn_t{0x1000}).has_value());
  EXPECT_FALSE(m.find(pfn_t{0x1001}).has_value());
  EXPECT_FALSE(m.find(pfn_t{0x300}).has_value());
  EXPECT_FALSE(m.find(pfn_t{0xff}).has_value());
  EXPECT_EQ(m.pfn_of(*b).value, 0x200u);
  EXPECT_TRUE(m.find(map_t::phys_type{0x20'4000}).has_value());
}

TEST_F(LinearMemorySegmentMap, SortedRegardlessOfInsertOrder) {
  map_t m = add(map_t{}, make(0, 0x300, 16, 0));
  m = add(m, make(1, 0x100, 16, 1));
  m = add(m, make(2, 0x200, 16, 2));
  const auto v = m.view();
  const auto segs = v.segments();
  EXPECT_EQ(segs.front().first_value(), 0x100u);
  EXPECT_EQ(segs.back().first_value(), 0x300u);
  EXPECT_TRUE(m.find(pfn_t{0x205}).has_value());
}

TEST_F(LinearMemorySegmentMap, RejectsOverlapInvalidAndFull) {
  map_t m = add(map_t{}, make(0, 0x100, 16, 0));
  EXPECT_EQ(m.check_insert(make(1, 0x108, 16, 0)).error(), error::already_exists);
  EXPECT_EQ(m.check_insert(make(1, 0xf8, 16, 0)).error(), error::already_exists);
  EXPECT_TRUE(m.check_insert(make(1, 0x110, 16, 0)).has_value()); // touching is fine
  auto bad = make(1, 0x400, 4, 0);
  bad.page_count = 5;
  EXPECT_EQ(m.check_insert(bad).error(), error::invalid_argument);
  m = add(m, make(1, 0x200, 4, 0));
  m = add(m, make(2, 0x300, 4, 0));
  m = add(m, make(3, 0x400, 4, 0));
  EXPECT_EQ(m.check_insert(make(4, 0x500, 4, 0)).error(), error::capacity_exceeded);
}

TEST_F(LinearMemorySegmentMap, RemoveAndStaleChange) {
  const map_t m1 = add(map_t{}, make(0, 0x100, 16, 0));
  const map_t m2 = add(m1, make(1, 0x200, 16, 1));
  EXPECT_EQ(m2.check_remove(pfn_t{0x123}).error(), error::not_found);
  auto rm = m2.check_remove(pfn_t{0x100});
  ASSERT_TRUE(rm.has_value());
  const auto m3 = m2.commit(*rm);
  ASSERT_TRUE(m3.has_value());
  EXPECT_FALSE(m3->find(pfn_t{0x105}).has_value());
  EXPECT_TRUE(m3->find(pfn_t{0x205}).has_value());
  EXPECT_TRUE(m2.find(pfn_t{0x105}).has_value()); // the old snapshot is untouched
  EXPECT_EQ(m1.commit(*rm).error(), error::try_again);
}

TEST_F(LinearMemorySegmentMap, FindPageIsReverseLookup) {
  const map_t m = add(map_t{}, make(0, 0x100, 16, 0));
  const auto h = m.find(pfn_t{0x104});
  ASSERT_TRUE(h.has_value());
  page &p = m.page_at(*h);
  const auto back = m.find_page(p);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->page_index, 4u);
}

} // namespace
