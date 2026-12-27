// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// runtime/kasan.hpp against real -fsanitize=kernel-address code: tests/runtime/kasan_targets.inc, built in outline
// and inline mode (and with -fno-sanitize-recover), calling the handlers defined in tests/runtime/kasan_handlers.cpp.
// This file itself is not instrumented.

#include "runtime/kasan_test_hooks.hpp"

#include <gtest/gtest.h>

#include "test_global.hpp"

#include <string>

namespace {

namespace rt = structo::rt;

struct targets {
  const char *name;
  int (*global_read)(std::size_t) noexcept;
  int (*heap_read)(const int *, std::size_t) noexcept;
  void (*heap_write)(char *, std::size_t) noexcept;
  long long (*heap_read8)(const char *, std::size_t) noexcept;
  void (*heap_write16)(char *, std::size_t) noexcept;
  int (*stack_read)(std::size_t) noexcept;
  int (*scope_read)(std::size_t) noexcept;
  int (*alloca_read)(std::size_t, std::size_t) noexcept;
  int (*vector_read)(std::size_t, std::size_t, std::size_t) noexcept;
};

#define KASAN_TEST_TABLE(ns)                                                                                           \
  targets {                                                                                                            \
    #ns, ns::global_read, ns::heap_read, ns::heap_write, ns::heap_read8, ns::heap_write16, ns::stack_read,             \
        ns::scope_read, ns::alloca_read, ns::vector_read                                                               \
  }

std::string log_text() { return kasan_test::log(); }

class KasanIntegrationTest : public ::testing::TestWithParam<targets> {
protected:
  void SetUp() override {
    if (!kasan_test::shadow_ready()) {
      GTEST_SKIP() << "could not map the shadow at 0x7fff8000";
    }
    kasan_test::clear_log();
  }
  void TearDown() override { kasan_test::release_all(); }

  static const targets &t() { return GetParam(); }
};

TEST_P(KasanIntegrationTest, InBoundsAccessesAreSilent) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    auto *ints = static_cast<int *>(kasan_test::alloc(10 * sizeof(int)));
    auto *bytes = static_cast<char *>(kasan_test::alloc(40));
    for (std::size_t i = 0; i < 10; ++i) {
      ints[i] = static_cast<int>(i);
    }
    int sum = 0;
    for (std::size_t i = 0; i < 10; ++i) {
      sum += t().global_read(i) + t().heap_read(ints, i);
    }
    for (std::size_t i = 0; i < 8; ++i) {
      sum += t().stack_read(i);
    }
    t().heap_write(bytes, 39);
    sum += static_cast<int>(t().heap_read8(bytes, 32));
    t().heap_write16(bytes, 16);
    sum += t().alloca_read(13, 12);
    volatile int keep = sum; // the values are irrelevant (some bytes are uninitialized); only the reports count
    static_cast<void>(keep);
    EXPECT_EQ(kasan_test::report_count, 0U) << log_text();
  }
}

TEST_P(KasanIntegrationTest, GlobalOutOfBounds) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    static_cast<void>(t().global_read(10));
    ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::global_out_of_bounds) << log_text();
    EXPECT_FALSE(kasan_test::last.get().is_write);
    EXPECT_EQ(kasan_test::last.get().size, sizeof(int));
    ASSERT_TRUE(kasan_test::last.get().has_global) << log_text();
    EXPECT_EQ(kasan_test::last.get().global.size, 10 * sizeof(int));
    EXPECT_NE(log_text().find("BUG: KASAN: global-out-of-bounds at pc 0x"), std::string::npos) << log_text();
    EXPECT_NE(log_text().find("Read of size 4 at addr 0x"), std::string::npos) << log_text();
    EXPECT_NE(log_text().find("table+0x28/0x28"), std::string::npos) << log_text();
  }
}

TEST_P(KasanIntegrationTest, HeapOutOfBoundsReadAndWrite) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    auto *ints = static_cast<int *>(kasan_test::alloc(10 * sizeof(int)));
    static_cast<void>(t().heap_read(ints, 10));
    ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::heap_out_of_bounds);
    EXPECT_EQ(kasan_test::last.get().address, reinterpret_cast<std::uintptr_t>(ints) + 40);

    auto *bytes = static_cast<char *>(kasan_test::alloc(13));
    t().heap_write(bytes, 13); // inside the last granule, past the object
    ASSERT_EQ(kasan_test::report_count, 2U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::heap_out_of_bounds);
    EXPECT_TRUE(kasan_test::last.get().is_write);
    EXPECT_EQ(kasan_test::last.get().size, 1U);
    EXPECT_NE(log_text().find("Write of size 1"), std::string::npos) << log_text();
  }
}

TEST_P(KasanIntegrationTest, WideAccessesStraddlingTheEnd) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    auto *bytes = static_cast<char *>(kasan_test::alloc(20));
    static_cast<void>(t().heap_read8(bytes, 16)); // bytes 16..23, object ends at 20
    ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
    EXPECT_EQ(kasan_test::last.get().size, 8U);
    EXPECT_EQ(kasan_test::last.get().first_bad, reinterpret_cast<std::uintptr_t>(bytes) + 20);
    t().heap_write16(bytes, 16);
    ASSERT_EQ(kasan_test::report_count, 2U) << log_text();
    EXPECT_EQ(kasan_test::last.get().size, 16U);
    EXPECT_TRUE(kasan_test::last.get().is_write);
  }
}

TEST_P(KasanIntegrationTest, UseAfterFree) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    auto *ints = static_cast<int *>(kasan_test::alloc(10 * sizeof(int)));
    kasan_test::free(ints);
    static_cast<void>(t().heap_read(ints, 3));
    ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::use_after_free);
    EXPECT_NE(log_text().find("BUG: KASAN: use-after-free"), std::string::npos) << log_text();
    kasan_test::free(ints);
    ASSERT_EQ(kasan_test::report_count, 2U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::double_free);
  }
}

TEST_P(KasanIntegrationTest, StackOutOfBounds) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    static_cast<void>(t().stack_read(8));
    ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::stack_out_of_bounds) << log_text();
    // The frame's redzones are gone once it returns: a second, in-bounds call is clean.
    static_cast<void>(t().stack_read(7));
    EXPECT_EQ(kasan_test::report_count, 1U) << log_text();
  }
}

TEST_P(KasanIntegrationTest, UseAfterScope) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    static_cast<void>(t().scope_read(1));
    ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::use_after_scope) << log_text();
  }
}

TEST_P(KasanIntegrationTest, AllocaOutOfBounds) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
#if !defined(__clang__)
  GTEST_SKIP() << "GCC does not instrument alloca/VLAs under -fsanitize=kernel-address (no __asan_alloca_poison)";
#endif
  static_cast<void>(t().alloca_read(5, 5));
  ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
  EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::alloca_out_of_bounds) << log_text();
  static_cast<void>(t().alloca_read(5, 4));
  EXPECT_EQ(kasan_test::report_count, 1U) << log_text();
  }
}

TEST_P(KasanIntegrationTest, VectorCapacityIsAContainerOverflow) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") {
    EXPECT_EQ(t().vector_read(16, 4, 3), 3);
    EXPECT_EQ(kasan_test::report_count, 0U) << log_text();
    static_cast<void>(t().vector_read(16, 4, 4)); // inside capacity, past size
    ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
    EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::container_overflow) << log_text();
    EXPECT_NE(log_text().find("BUG: KASAN: container-overflow"), std::string::npos) << log_text();
    // The vector unpoisons its storage before freeing it: later heap users are not affected.
    EXPECT_EQ(t().vector_read(16, 16, 15), 15);
    EXPECT_EQ(kasan_test::report_count, 1U) << log_text();
  }
}

std::string mode_name(const ::testing::TestParamInfo<targets> &info) {
  RELOCO_UNSAFE("only this thread uses the runtime's report log") { return info.param.name; }
}

targets outline_targets() {
  RELOCO_UNSAFE("the functions are the instrumented ones, and the name is a literal") {
    return KASAN_TEST_TABLE(kasan_outline);
  }
}
targets inline_targets() {
  RELOCO_UNSAFE("the functions are the instrumented ones, and the name is a literal") {
    return KASAN_TEST_TABLE(kasan_inline);
  }
}

INSTANTIATE_TEST_SUITE_P(Modes, KasanIntegrationTest, ::testing::Values(outline_targets(), inline_targets()),
                         mode_name);

class KasanFatalTest : public ::testing::Test {
protected:
  void SetUp() override {
    if (!kasan_test::shadow_ready()) {
      GTEST_SKIP() << "could not map the shadow at 0x7fff8000";
    }
  }
};

TEST_F(KasanFatalTest, NoRecoverHaltsAfterReporting) {
  EXPECT_EQ(kasan_fatal::global_read(9), 10);
  EXPECT_DEATH(static_cast<void>(kasan_fatal::global_read(10)), "BUG: KASAN: global-out-of-bounds");
}

#if defined(KASAN_TEST_GCC_TARGETS)
class KasanGccTest : public KasanFatalTest {
protected:
  void SetUp() override {
    KasanFatalTest::SetUp();
    kasan_test::clear_log();
  }
  void TearDown() override { kasan_test::release_all(); }
};

TEST_F(KasanGccTest, PointerComparisonAcrossObjectsIsReported) {
  auto *a = static_cast<int *>(kasan_test::alloc(4 * sizeof(int)));
  auto *b = static_cast<int *>(kasan_test::alloc(4 * sizeof(int)));
  EXPECT_TRUE(kasan_gcc::less(a, a + 4));
  EXPECT_EQ(kasan_gcc::distance(a, a + 4), 4);
  EXPECT_EQ(kasan_test::report_count, 0U) << log_text();
  static_cast<void>(kasan_gcc::less(a, b));
  ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
  EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::invalid_pointer_pair);
  static_cast<void>(kasan_gcc::distance(a, b));
  ASSERT_EQ(kasan_test::report_count, 2U) << log_text();
  EXPECT_NE(log_text().find("BUG: KASAN: invalid-pointer-pair"), std::string::npos) << log_text();
}

TEST_F(KasanGccTest, UseAfterReturnInstrumentationRunsOnTheRealStack) {
  EXPECT_EQ(kasan_gcc::frame(7), 8);
  static_cast<void>(kasan_gcc::frame(8));
  ASSERT_EQ(kasan_test::report_count, 1U) << log_text();
  EXPECT_EQ(kasan_test::last.get().bug, rt::kasan_bug::stack_out_of_bounds) << log_text();
}
#endif

} // namespace
