// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "test_global.hpp"
#include <reloco/mem.hpp>
#include <structo/arch/per_domain_ptr.hpp>

#include <atomic>
#include <cstddef>
#include <type_traits>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>

// Test fixtures index raw buffers freely; bounds are checked by the assertions.

using structo::arch::per_domain_ptr;

namespace {

// Tag without a current-domain fast path: per_domain_ptr must fall back
// to combining Tag::current() with get_ptr()/set_ptr(). Modeled loosely
// on Arm RME World IDs (root / secure / realm / normal).
struct array_backed_tag {
  static inline constexpr std::size_t max_domains = 4;
  static inline const test_global<reloco::array<void *, max_domains>> slots;
  static inline std::atomic<std::size_t> current_domain{0};

  static void reset() noexcept {
    RELOCO_UNSAFE("only this thread uses the slots.get()") {
      for (auto &slot : slots.get()) {
        slot = nullptr;
      }
      current_domain = 0;
    }
  }

  static void *get_ptr(std::size_t domain) noexcept {
    RELOCO_UNSAFE("only this thread uses the slots.get()") { return slots.get()[domain]; }
  }
  static void set_ptr(std::size_t domain, void *ptr) noexcept {
    RELOCO_UNSAFE("only this thread uses the slots; the pointee outlives them") {
      slots.get()[domain] = reloco::unsafe_unbound(ptr);
    }
  }

  static std::size_t current() noexcept { return current_domain; }
};

// Tag exposing a dedicated current-domain fast path (tracked separately
// from the regular per-domain slots so tests can tell which path was
// actually used), plus a custom domain_id_type to exercise that
// resolution path too.
struct fast_path_tag {
  using domain_id_type = int;

  static inline constexpr std::size_t max_domains = 4;
  static inline const test_global<reloco::array<void *, max_domains>> slots;
  static inline void *current_slot = nullptr;
  static inline std::atomic<int> get_current_calls{0};
  static inline std::atomic<int> set_current_calls{0};

  static void reset() noexcept {
    RELOCO_UNSAFE("only this thread uses the slots.get()") {
      for (auto &slot : slots.get()) {
        slot = nullptr;
      }
      current_slot = nullptr;
      get_current_calls = 0;
      set_current_calls = 0;
    }
  }

  static void *get_ptr(int domain) noexcept {
    RELOCO_UNSAFE("only this thread uses the slots.get()") { return slots.get()[static_cast<std::size_t>(domain)]; }
  }
  static void set_ptr(int domain, void *ptr) noexcept {
    RELOCO_UNSAFE("only this thread uses the slots; the pointee outlives them") {
      slots.get()[static_cast<std::size_t>(domain)] = reloco::unsafe_unbound(ptr);
    }
  }

  static void *get_current_ptr() noexcept {
    RELOCO_UNSAFE("only this thread uses the slots.get()") {
      ++get_current_calls;
      return current_slot;
    }
  }
  static void set_current_ptr(void *ptr) noexcept {
    RELOCO_UNSAFE("only this thread uses the slots.get()") {
      ++set_current_calls;
      current_slot = reloco::unsafe_unbound(ptr);
    }
  }
};

/** @brief Fixture for `per_domain_ptr<array_backed_tag, T>` tests; resets the Tag's mutable static state before each
 * test. */
class PerDomainPtrArrayBackedTest : public ::testing::Test {
protected:
  void SetUp() override { array_backed_tag::reset(); }
};

/** @brief Fixture for `per_domain_ptr<fast_path_tag, T>` tests; resets the Tag's mutable static state before each test.
 */
class PerDomainPtrFastPathTest : public ::testing::Test {
protected:
  void SetUp() override { fast_path_tag::reset(); }
};

} // namespace

TEST_F(PerDomainPtrArrayBackedTest, ExplicitDomainGetSetRoundTripsThroughTagStorage) {
  RELOCO_UNSAFE("only this thread uses the slots.get()") {
    using ptr = per_domain_ptr<array_backed_tag, int>;
    int value = 42;

    EXPECT_EQ(ptr::get(2), nullptr);
    ptr::set(2, &value);
    EXPECT_EQ(ptr::get(2), &value);
    EXPECT_EQ(array_backed_tag::slots.get()[2], &value);
  }
}

TEST_F(PerDomainPtrArrayBackedTest, ExplicitDomainSlotsAreIndependent) {
  using ptr = per_domain_ptr<array_backed_tag, int>;
  int secure = 1;
  int realm = 2;

  ptr::set(1, &secure);
  ptr::set(2, &realm);

  EXPECT_EQ(ptr::get(1), &secure);
  EXPECT_EQ(ptr::get(2), &realm);
}

TEST_F(PerDomainPtrArrayBackedTest, CurrentDomainAccessorsFallBackToTagCurrentWhenNoFastPathExists) {
  RELOCO_UNSAFE("only this thread uses the slots.get()") {
    using ptr = per_domain_ptr<array_backed_tag, int>;
    int value = 7;

    array_backed_tag::current_domain = 3;
    ptr::set(&value);

    EXPECT_EQ(array_backed_tag::slots.get()[3], &value);
    EXPECT_EQ(ptr::get(), &value);

    array_backed_tag::current_domain = 0;
    EXPECT_EQ(ptr::get(), nullptr); // a different "current" domain has its own, still-empty slot
  }
}

TEST_F(PerDomainPtrArrayBackedTest, SettingNullptrClearsASlot) {
  using ptr = per_domain_ptr<array_backed_tag, int>;
  int value = 9;

  ptr::set(1, &value);
  ASSERT_EQ(ptr::get(1), &value);

  ptr::set(1, nullptr);
  EXPECT_EQ(ptr::get(1), nullptr);
}

TEST_F(PerDomainPtrFastPathTest, CurrentDomainAccessorsPreferTagsFastPathOverCurrentPlusGetPtr) {
  RELOCO_UNSAFE("only this thread uses the slots.get()") {
    using ptr = per_domain_ptr<fast_path_tag, int>;
    int value = 11;

    ptr::set(&value);

    EXPECT_EQ(fast_path_tag::set_current_calls, 1);
    EXPECT_EQ(fast_path_tag::current_slot, &value);
    // The regular per-domain slots must be untouched: the fast path bypasses them entirely.
    for (const auto &slot : fast_path_tag::slots.get()) {
      EXPECT_EQ(slot, nullptr);
    }

    EXPECT_EQ(ptr::get(), &value);
    EXPECT_EQ(fast_path_tag::get_current_calls, 1);
  }
}

TEST_F(PerDomainPtrFastPathTest, ExplicitDomainAccessorsStillUseGetPtrSetPtrRegardlessOfFastPath) {
  RELOCO_UNSAFE("only this thread uses the slots.get()") {
    using ptr = per_domain_ptr<fast_path_tag, int>;
    int value = 13;

    ptr::set(2, &value);

    EXPECT_EQ(fast_path_tag::set_current_calls, 0);
    EXPECT_EQ(fast_path_tag::slots.get()[2], &value);
    EXPECT_EQ(ptr::get(2), &value);
    EXPECT_EQ(fast_path_tag::get_current_calls, 0);
  }
}

TEST_F(PerDomainPtrFastPathTest, CustomDomainIdTypeFromTagIsHonored) {
  using ptr = per_domain_ptr<fast_path_tag, int>;
  static_assert(std::is_same_v<ptr::domain_id_type, int>,
                "domain_id_type must come from Tag::domain_id_type when provided");
}
