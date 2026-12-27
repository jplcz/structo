// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Proves linear_memory_segment_map is a drop-in map for memory_hotplug, memory_segment_lookup and
// memory_segment_os_traits, with 1 MiB hot-plug blocks that touch each other.

#include <gtest/gtest.h>
#include <reloco/mem.hpp>

#include <structo/linear_memory_segment_map.hpp>
#include <structo/memory_hotplug.hpp>
#include <structo/memory_segment_lookup.hpp>
#include <structo/memory_segment_os_traits.hpp>

#include <reloco/array.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>

namespace {

using namespace structo;

struct ipage {
  std::uint16_t order{0};
  bool is_free{false};
};
struct inode {
  std::uint8_t node{0};
};
using imap = fixed_linear_memory_segment_map<ipage, inode, 4>;
using ipfn = imap::pfn_type;

constexpr std::size_t k_block_pages = 256; // 1 MiB at 4 KiB pages

struct single_thread_traits {
  static constexpr std::size_t shards = 1;
  static std::size_t current_shard() noexcept { return 0; }
  using mutex_type = std::mutex;
  static void wait(std::atomic<std::uint32_t> &, std::uint32_t) noexcept {}
  static void wake_all(std::atomic<std::uint32_t> &) noexcept {}
};

using ihotplug = memory_hotplug<imap, single_thread_traits>;
const ihotplug g_hp; // shared: every operation is const, and synchronized inside
struct hp_provider {
  static const ihotplug &hotplug() noexcept {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") { return g_hp; }
  }
};
using hp_lookup = memory_segment_lookup<hotplug_segment_source<hp_provider>>;

struct hp_map_provider {
  static imap::map_type map() noexcept {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") {
      auto g = g_hp.read();
      return reloco::unsafe_unbound(g->view());
    }
  }
};
struct ptr_traits : memory_segment_os_traits<ptr_traits, hp_map_provider, ipage, ipage *> {
  static std::uint16_t buddy_order(os_page_type p) noexcept {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") { return p->order; }
  }
  static void set_buddy_order(os_page_type p, std::uint16_t o) noexcept {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") { p->order = o; }
  }
  static bool is_buddy_free(os_page_type p) noexcept {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") { return p->is_free; }
  }
  static void set_buddy_free(os_page_type p, bool f) noexcept {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") { p->is_free = f; }
  }
};

class LinearIntegration : public ::testing::Test {
protected:
  void SetUp() override {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") {
      // Two adjacent 1 MiB blocks (no section alignment needed) plus an odd-sized one.
      ASSERT_TRUE(
          g_hp.add({ipfn{0x1000}, k_block_pages, inode{0}, reloco::span<ipage>(a_.data(), a_.size())}).has_value());
      ASSERT_TRUE(
          g_hp.add({ipfn{0x1100}, k_block_pages, inode{1}, reloco::span<ipage>(b_.data(), b_.size())}).has_value());
      ASSERT_TRUE(g_hp.add({ipfn{0x5003}, 5, inode{2}, reloco::span<ipage>(c_.data(), c_.size())}).has_value());
    }
  }
  void TearDown() override {
    RELOCO_UNSAFE("only this thread uses the global map; the pages are static") {
      (void)g_hp.remove(ipfn{0x1000}, [](const imap::segment &) {});
      (void)g_hp.remove(ipfn{0x1100}, [](const imap::segment &) {});
      (void)g_hp.remove(ipfn{0x5003}, [](const imap::segment &) {});
    }
  }
  reloco::array<ipage, k_block_pages> a_{};
  reloco::array<ipage, k_block_pages> b_{};
  reloco::array<ipage, 5> c_{};
};

TEST_F(LinearIntegration, LookupFindsAcrossAdjacentBlocks) {
  hp_lookup lk;
  const auto p = lk.pfn_to_page(0x10ff);
  const auto q = lk.pfn_to_page(0x1100);
  ASSERT_NE(p, nullptr);
  ASSERT_NE(q, nullptr);
  EXPECT_NE(p, q);
  EXPECT_EQ(p, &a_[255]);
  EXPECT_EQ(q, b_.data());
  EXPECT_NE(lk.pfn_to_page(0x5007), nullptr);
  EXPECT_EQ(lk.pfn_to_page(0x5008), nullptr);
}

TEST_F(LinearIntegration, HotRemoveQuiescesAndUnpublishes) {
  RELOCO_UNSAFE("only this thread uses the global map; the pages are static") {
    bool called = false;
    ASSERT_TRUE(g_hp.remove(ipfn{0x1100},
                            [&](const imap::segment &s) {
                              called = true;
                              EXPECT_EQ(s.page_count, k_block_pages);
                            })
                    .has_value());
    EXPECT_TRUE(called);
    hp_lookup lk;
    EXPECT_NE(lk.pfn_to_page(0x10ff), nullptr);
    EXPECT_EQ(lk.pfn_to_page(0x1100), nullptr);
    EXPECT_FALSE(g_hp.remove(ipfn{0x1100}, [](const imap::segment &) {}).has_value()); // already gone
    // Re-add after removal (balloon in again).
    ASSERT_TRUE(
        g_hp.add({ipfn{0x1100}, k_block_pages, inode{1}, reloco::span<ipage>(b_.data(), b_.size())}).has_value());
    EXPECT_NE(lk.pfn_to_page(0x1100), nullptr);
  }
}

TEST_F(LinearIntegration, OverlappingHotAddRejected) {
  RELOCO_UNSAFE("only this thread uses the global map; the pages are static") {
    reloco::array<ipage, 16> extra{};
    EXPECT_FALSE(g_hp.add({ipfn{0x10f8}, 16, inode{3}, reloco::span<ipage>(extra.data(), extra.size())}).has_value());
  }
}

TEST_F(LinearIntegration, OsTraitsSameZonePerBlock) {
  const auto a_last = ptr_traits::from_pfn(0x10ff);
  const auto b_first = ptr_traits::from_pfn(0x1100);
  const auto a_first = ptr_traits::from_pfn(0x1000);
  ASSERT_TRUE(a_last.has_value() && b_first.has_value() && a_first.has_value());
  EXPECT_TRUE(ptr_traits::is_same_zone(*a_first, *a_last));
  EXPECT_FALSE(ptr_traits::is_same_zone(*a_last, *b_first)); // adjacent blocks are separate zones
  EXPECT_EQ(ptr_traits::to_pfn(*b_first), 0x1100u);
  EXPECT_FALSE(ptr_traits::from_pfn(0x3000).has_value());
}

} // namespace
