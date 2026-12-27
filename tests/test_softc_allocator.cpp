// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <reloco/lifetime.hpp>
#include <structo/softc_allocator.hpp>

#include <reloco/allocator.hpp>
#include <reloco/default_allocator.hpp>
#include <reloco/pool_allocator.hpp>
#include <reloco/spin_lock.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace {

struct counting_tag {};

struct RELOCO_OWNER counting_upstream {
  // Counted through shared access: allocator operations take the context as `&self`.
  mutable std::atomic<std::size_t> allocs{0};
  mutable std::atomic<std::size_t> frees{0};
  mutable std::atomic<std::size_t> live_bytes{0};
  reloco::allocator_ref inner = reloco::default_allocator();
};

} // namespace

namespace reloco {
template <> struct allocator_traits<counting_tag> {
  using context_type = counting_upstream;
  static result<mem_block> allocate(value_ref<const context_type> ctx, std::size_t bytes,
                                    std::size_t alignment) noexcept {
    RELOCO_UNSAFE("the block goes to the caller, who frees it") {
      auto blk = ctx->inner.allocate(bytes, alignment);
      if (blk) {
        ++ctx->allocs;
        ctx->live_bytes += blk->size;
      }
      return blk;
    }
  }
  static void deallocate(value_ref<const context_type> ctx, void *ptr, std::size_t bytes) noexcept {
    RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
      ++ctx->frees;
      ctx->live_bytes -= bytes;
      ctx->inner.deallocate(ptr, bytes);
    }
  }
};
} // namespace reloco

namespace {

// Per-block header overhead of a normal (max_align_t-aligned) block.
constexpr std::size_t H = alignof(std::max_align_t);

using alloc_t = structo::softc_allocator<reloco::spin_lock, 32, 128, 512>;

structo::softc_allocator_options opts(std::size_t align, std::size_t cap, bool zero) {
  structo::softc_allocator_options o;
  o.alignment = align;
  o.max_cached_bytes = cap;
  o.zero_on_allocate = zero;
  return o;
}

class RELOCO_OWNER SoftcAllocatorTest : public ::testing::Test {
protected:
  counting_upstream up_;
  reloco::allocator_ref up_ref() RELOCO_LIFETIMEBOUND { return reloco::allocator_ref(counting_tag{}, up_); }
};

TEST_F(SoftcAllocatorTest, RoundsUpToClassSize) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref());
    auto ref = a.ref();
    auto b1 = ref.allocate(20, 8);
    auto b2 = ref.allocate(33, 8);
    auto b3 = ref.allocate(512, 8);
    ASSERT_TRUE(b1 && b2 && b3);
    EXPECT_EQ(b1->size, 32U);
    EXPECT_EQ(b2->size, 128U);
    EXPECT_EQ(b3->size, 512U);
    ref.deallocate(b1->ptr, b1->size);
    ref.deallocate(b2->ptr, b2->size);
    ref.deallocate(b3->ptr, b3->size);
  }
}

TEST_F(SoftcAllocatorTest, ReusesFreedBlocksWithoutUpstream) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref());
    auto ref = a.ref();
    auto first = ref.allocate(100, 8);
    ASSERT_TRUE(first);
    void *p = first->ptr;
    ref.deallocate(first->ptr, 100);
    EXPECT_EQ(up_.allocs, 1U);
    EXPECT_EQ(up_.frees, 0U);
    for (int i = 0; i < 1000; ++i) {
      auto again = ref.allocate(70, 8);
      ASSERT_TRUE(again);
      EXPECT_EQ(again->ptr, p);
      ref.deallocate(again->ptr, again->size);
    }
    EXPECT_EQ(up_.allocs, 1U);
    EXPECT_EQ(up_.frees, 0U);
    const auto s = a.stats();
    EXPECT_EQ(s.cache_hits, 1000U);
    EXPECT_EQ(s.cache_misses, 1U);
    EXPECT_EQ(s.cached_blocks, 1U);
    EXPECT_EQ(s.cached_bytes, 128U + H);
  }
}

TEST_F(SoftcAllocatorTest, OversizeGoesToUpstreamAndIsNotCached) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref());
    auto ref = a.ref();
    auto big = ref.allocate(4000, 16);
    ASSERT_TRUE(big);
    EXPECT_GE(big->size, 4000U);
    ref.deallocate(big->ptr, 4000);
    EXPECT_EQ(up_.frees, 1U);
    EXPECT_EQ(a.stats().cached_bytes, 0U);
  }
}

TEST_F(SoftcAllocatorTest, OverAlignedBlocksAreAlignedAndNeverCached) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref(), opts(16, ~std::size_t{0}, false));
    auto ref = a.ref();
    auto r = ref.allocate(100, 256);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->size, 128U);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(r->ptr) % 256, 0U);
    ref.deallocate(r->ptr, r->size);
    EXPECT_EQ(up_.frees, 1U);
    EXPECT_EQ(up_.live_bytes, 0U);
    EXPECT_EQ(a.stats().cached_bytes, 0U);
  }
}

TEST_F(SoftcAllocatorTest, BorrowsFromLargerClassWithinPercent) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    structo::softc_allocator_options o = opts(16, ~std::size_t{0}, false);
    o.borrow_percent = 300; // 32 -> 128 is +300%
    alloc_t a(up_ref(), o);
    auto ref = a.ref();
    auto big = ref.allocate(128, 8);
    ASSERT_TRUE(big);
    void *p = big->ptr;
    ref.deallocate(big->ptr, big->size);
    auto small = ref.allocate(20, 8);
    ASSERT_TRUE(small);
    EXPECT_EQ(small->ptr, p);
    EXPECT_EQ(small->size, 128U);
    EXPECT_EQ(a.stats().borrowed, 1U);
    EXPECT_EQ(up_.allocs, 1U);
    ref.deallocate(small->ptr, small->size);
    EXPECT_EQ(a.stats().cached_bytes, 128U + H);
  }
}

TEST_F(SoftcAllocatorTest, ExpandInPlaceUsesRealClassOfBorrowedBlock) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    structo::softc_allocator_options o = opts(16, ~std::size_t{0}, false);
    o.borrow_percent = 300;
    alloc_t a(up_ref(), o);
    auto ref = a.ref();
    auto big = ref.allocate(128, 8);
    ASSERT_TRUE(big);
    ref.deallocate(big->ptr, big->size);
    auto blk = ref.allocate(20, 8); // borrows the 128-byte block
    ASSERT_TRUE(blk);
    ASSERT_EQ(blk->size, 128U);
    auto grown = ref.expand_in_place(blk->ptr, 20, 100);
#if !RELOCO_ASAN_ENABLED
  EXPECT_TRUE(grown);
#endif
  ref.deallocate(blk->ptr, blk->size);
  }
}

TEST_F(SoftcAllocatorTest, DoesNotBorrowBeyondPercentOrWhenDisabled) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    structo::softc_allocator_options o = opts(16, ~std::size_t{0}, false);
    o.borrow_percent = 50; // 32 -> 128 too far
    alloc_t a(up_ref(), o);
    auto ref = a.ref();
    auto big = ref.allocate(128, 8);
    ASSERT_TRUE(big);
    ref.deallocate(big->ptr, big->size);
    auto small = ref.allocate(20, 8);
    ASSERT_TRUE(small);
    EXPECT_EQ(small->size, 32U);
    EXPECT_EQ(a.stats().borrowed, 0U);
    EXPECT_EQ(up_.allocs, 2U);
    ref.deallocate(small->ptr, small->size);
  }
}

TEST_F(SoftcAllocatorTest, TrimReleasesLargestFirst) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref());
    auto ref = a.ref();
    auto s = ref.allocate(32, 8);
    auto m = ref.allocate(128, 8);
    auto l = ref.allocate(512, 8);
    ASSERT_TRUE(s && m && l);
    ref.deallocate(s->ptr, 32);
    ref.deallocate(m->ptr, 128);
    ref.deallocate(l->ptr, 512);
    EXPECT_EQ(a.stats().cached_bytes, 672U + 3 * H);
    // Largest first: 512 and 128 go, 32 stays (<= 160).
    EXPECT_EQ(a.trim(160), 512U + 128U + 2 * H);
    EXPECT_EQ(a.stats().cached_bytes, 32U + H);
    EXPECT_EQ(a.trim(), 32U + H);
    EXPECT_EQ(a.stats().cached_blocks, 0U);
    EXPECT_EQ(up_.live_bytes, 0U);
  }
}

TEST_F(SoftcAllocatorTest, CapPreventsCaching) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref(), opts(16, 128 + H, false));
    auto ref = a.ref();
    auto x = ref.allocate(128, 8);
    auto y = ref.allocate(128, 8);
    ASSERT_TRUE(x && y);
    ref.deallocate(x->ptr, 128);
    ref.deallocate(y->ptr, 128);
    EXPECT_EQ(a.stats().cached_bytes, 128U + H);
    EXPECT_EQ(up_.frees, 1U);
    EXPECT_EQ(a.stats().returned_to_upstream, 1U);
    a.set_max_cached_bytes(0);
    EXPECT_EQ(a.stats().cached_bytes, 0U);
    EXPECT_EQ(up_.frees, 2U);
  }
}

TEST_F(SoftcAllocatorTest, ZeroOnAllocateClearsRecycledBlocks) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref(), opts(16, ~std::size_t{0}, true));
    auto ref = a.ref();
    auto b = ref.allocate(128, 8);
    ASSERT_TRUE(b);
    auto *bytes = static_cast<unsigned char *>(b->ptr);
    for (std::size_t i = 0; i < b->size; ++i)
      bytes[i] = 0xAB;
    ref.deallocate(b->ptr, b->size);
    auto c = ref.allocate(128, 8);
    ASSERT_TRUE(c);
    const auto *cb = static_cast<const unsigned char *>(c->ptr);
    // The first word is the free-list link, so only zeroing makes it null again.
    for (std::size_t i = 0; i < c->size; ++i)
      ASSERT_EQ(cb[i], 0U);
    ref.deallocate(c->ptr, c->size);
  }
}

TEST_F(SoftcAllocatorTest, ReallocateCopiesAcrossClasses) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    alloc_t a(up_ref());
    auto ref = a.ref();
    ASSERT_TRUE(ref.can_reallocate());
    auto b = ref.allocate(32, 8);
    ASSERT_TRUE(b);
    auto *bytes = static_cast<unsigned char *>(b->ptr);
    for (std::size_t i = 0; i < 32; ++i)
      bytes[i] = static_cast<unsigned char>(i);
    auto g = ref.reallocate(b->ptr, 32, 300, 8);
    ASSERT_TRUE(g);
    EXPECT_EQ(g->size, 512U);
    const auto *gb = static_cast<const unsigned char *>(g->ptr);
    for (std::size_t i = 0; i < 32; ++i)
      EXPECT_EQ(gb[i], static_cast<unsigned char>(i));
    ref.deallocate(g->ptr, 300);
  }
}

TEST_F(SoftcAllocatorTest, DestructorReturnsCacheToUpstream) {
  RELOCO_UNSAFE("each block is freed once, with the size it was allocated with") {
    {
      alloc_t a(up_ref());
      auto ref = a.ref();
      auto b = ref.allocate(40, 8);
      ASSERT_TRUE(b);
      ref.deallocate(b->ptr, 40);
      EXPECT_EQ(up_.frees, 0U);
    }
    EXPECT_EQ(up_.frees, 1U);
    EXPECT_EQ(up_.live_bytes, 0U);
  }
}

TEST_F(SoftcAllocatorTest, TraitsAndCapabilities) {
  static_assert(!std::is_copy_constructible_v<alloc_t>);
  static_assert(!std::is_move_constructible_v<alloc_t>);
  alloc_t a(up_ref());
  auto ref = a.ref();
  EXPECT_FALSE(ref.can_advise());
}

} // namespace

