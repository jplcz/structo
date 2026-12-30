// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// kasan_runtime logic against a test arena with its own shadow; no compiler instrumentation involved (see
// test_kasan_runtime_integration.cpp for that).

#include <gtest/gtest.h>

#include "test_cell.hpp"
#include "test_global.hpp"
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <structo/runtime/kasan.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace {

namespace rt = structo::rt;

constexpr std::size_t arena_size = 4096;
alignas(4096) const test_global<reloco::array<std::uint8_t, arena_size>> arena;
const test_global<reloco::array<std::uint8_t, arena_size / rt::kasan_granule>> arena_shadow;
const test_global<std::vector<rt::kasan_report>> reports;
std::atomic<bool> enabled_flag{true};

std::uintptr_t arena_base() {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    return reinterpret_cast<std::uintptr_t>(arena.get().data());
  }
}

template <bool MultiShot> struct arena_traits {
  static inline std::atomic<std::uintptr_t> shadow_offset{0}; // set per test: an atomic, not a `static mut`
  static constexpr bool multi_shot = MultiShot;
  static bool enabled() noexcept { return enabled_flag; }
  static bool has_shadow(std::uintptr_t address, std::size_t size) noexcept {
    return address >= arena_base() && size <= arena_size && address - arena_base() <= arena_size - size;
  }
  static void report(const rt::kasan_report &r) noexcept {
    RELOCO_UNSAFE("only this thread uses the arena, its shadow and the report log") {
      reports.get().push_back(reloco::unsafe_unbound(r));
    }
  }
  [[noreturn]] static void halt(const rt::kasan_report &r) noexcept {
    RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
      std::fprintf(stderr, "halted: %s\n", rt::kasan_bug_name(r.bug));
      std::abort();
    }
  }
};

using multi = arena_traits<true>;
using single = arena_traits<false>;
using kasan = rt::kasan_runtime<multi>;

std::string hex(std::uintptr_t v, int digits) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    reloco::array<char, 40> buf{};
    const int n = std::snprintf(buf.data(), buf.size(), "0x%0*llx", digits, static_cast<unsigned long long>(v));
    return std::string(buf.data(), static_cast<std::size_t>(n));
  }
}

std::string text(const rt::kasan_report &r) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    std::string out;
    microfmt::format_to(microfmt::sink{&out,
                                       [](void *ctx, microfmt::string_view sv) noexcept {
                                         static_cast<std::string *>(ctx)->append(sv.data(), sv.size());
                                       }},
                        "{}", r);
    return out;
  }
}

class KasanRuntimeTest : public ::testing::Test {
protected:
  void SetUp() override {
    RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
      const std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(arena_shadow.get().data()) - (arena_base() >> 3);
      multi::shadow_offset = offset;
      single::shadow_offset = offset;
      for (auto &b : arena_shadow.get()) {
        b = 0;
      }
      reports.get().clear();
      enabled_flag = true;
    }
  }

  static std::uintptr_t at(std::size_t offset) { return arena_base() + offset; }
  static std::uint8_t shadow(std::size_t offset) {
    RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
      return arena_shadow.get()[offset / rt::kasan_granule];
    }
  }
};

TEST_F(KasanRuntimeTest, ShadowAddressIsOneBytePerGranule) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    EXPECT_EQ(kasan::shadow_address(at(0)), reinterpret_cast<std::uintptr_t>(arena_shadow.get().data()));
    EXPECT_EQ(kasan::shadow_address(at(8)), reinterpret_cast<std::uintptr_t>(arena_shadow.get().data()) + 1);
    EXPECT_EQ(kasan::shadow_address(at(15)), reinterpret_cast<std::uintptr_t>(arena_shadow.get().data()) + 1);
  }
}

TEST_F(KasanRuntimeTest, UnpoisonMarksPartialTrailingGranule) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::poison(at(0), 64, rt::kasan_shadow::heap_redzone);
    kasan::unpoison(at(0), 13);
    EXPECT_EQ(shadow(0), 0);
    EXPECT_EQ(shadow(8), 5);
    EXPECT_EQ(shadow(16), rt::kasan_shadow::heap_redzone);
    EXPECT_TRUE(kasan::check(at(12), 1, false, 0));
    EXPECT_TRUE(kasan::check(at(0), 13, false, 0));
    EXPECT_FALSE(kasan::check(at(13), 1, false, 0));
    ASSERT_EQ(reports.get().size(), 1U);
    EXPECT_EQ(reports.get()[0].first_bad, at(13));
  }
}

TEST_F(KasanRuntimeTest, HeapOverflowIsReportedAtFirstBadByte) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::on_alloc(at(64), 20, 64);
    EXPECT_EQ(shadow(64), 0);
    EXPECT_EQ(shadow(72), 0);
    EXPECT_EQ(shadow(80), 4);
    EXPECT_EQ(shadow(88), rt::kasan_shadow::heap_redzone);
    EXPECT_TRUE(kasan::check(at(64), 20, true, 0));
    EXPECT_FALSE(kasan::check(at(80), 8, true, 0x1234));
    ASSERT_EQ(reports.get().size(), 1U);
    const rt::kasan_report &r = reports.get()[0];
    EXPECT_EQ(r.bug, rt::kasan_bug::heap_out_of_bounds); // partial granule: the kind of the next one
    EXPECT_TRUE(r.is_write);
    EXPECT_EQ(r.address, at(80));
    EXPECT_EQ(r.size, 8U);
    EXPECT_EQ(r.first_bad, at(84));
    EXPECT_EQ(r.return_address, 0x1234U);
    EXPECT_FALSE(r.fatal);
  }
}

TEST_F(KasanRuntimeTest, UseAfterFreeDoubleFreeAndInvalidFree) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::on_alloc(at(128), 32, 32);
    ASSERT_TRUE(kasan::on_free(at(128), 32));
    EXPECT_EQ(shadow(128), rt::kasan_shadow::heap_free);
    EXPECT_FALSE(kasan::check(at(136), 4, false, 0));
    ASSERT_EQ(reports.get().size(), 1U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::use_after_free);

    EXPECT_FALSE(kasan::on_free(at(128), 32));
    ASSERT_EQ(reports.get().size(), 2U);
    EXPECT_EQ(reports.get()[1].bug, rt::kasan_bug::double_free);
    EXPECT_TRUE(reports.get()[1].is_free);

    kasan::on_alloc(at(256), 32, 64);
    EXPECT_FALSE(kasan::on_free(at(260), 32)); // not the start of the object
    EXPECT_FALSE(kasan::on_free(at(288), 32)); // its redzone
    ASSERT_EQ(reports.get().size(), 4U);
    EXPECT_EQ(reports.get()[2].bug, rt::kasan_bug::invalid_free);
    EXPECT_EQ(reports.get()[3].bug, rt::kasan_bug::invalid_free);
    EXPECT_EQ(shadow(256), 0); // nothing was poisoned
  }
}

TEST_F(KasanRuntimeTest, NullWildAndUntrackedAccesses) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    EXPECT_FALSE(kasan::check(16, 4, false, 0));
    EXPECT_FALSE(kasan::check(~std::uintptr_t{0} - 2, 8, true, 0));
    EXPECT_TRUE(kasan::check(at(arena_size) + 4096, 8, false, 0)); // no shadow: not checked
    EXPECT_TRUE(kasan::check(at(0), 0, false, 0));                 // empty access
    ASSERT_EQ(reports.get().size(), 2U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::null_ptr_deref);
    EXPECT_EQ(reports.get()[1].bug, rt::kasan_bug::wild_memory_access);
    EXPECT_EQ(reports.get()[0].dump_valid, 0);
  }
}

TEST_F(KasanRuntimeTest, DisabledRuntimeNeitherChecksNorTouchesShadow) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    enabled_flag = false;
    kasan::poison(at(0), 64, rt::kasan_shadow::heap_free);
    EXPECT_EQ(shadow(0), 0);
    enabled_flag = true;
    kasan::poison(at(0), 64, rt::kasan_shadow::heap_free);
    enabled_flag = false;
    EXPECT_TRUE(kasan::check(at(0), 8, false, 0));
    EXPECT_TRUE(reports.get().empty());
  }
}

TEST_F(KasanRuntimeTest, SingleShotReportsOnlyTheFirstBugUntilRearmed) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    using once = rt::kasan_runtime<single>;
    once::rearm();
    once::poison(at(0), 64, rt::kasan_shadow::heap_free);
    EXPECT_FALSE(once::check(at(0), 1, false, 0));
    EXPECT_FALSE(once::check(at(8), 1, false, 0)); // still detected, not reported
    EXPECT_EQ(reports.get().size(), 1U);
    once::rearm();
    EXPECT_FALSE(once::check(at(16), 1, false, 0));
    EXPECT_EQ(reports.get().size(), 2U);
  }
}

TEST_F(KasanRuntimeTest, FatalAccessHalts) {
  kasan::poison(at(0), 64, rt::kasan_shadow::heap_free);
  EXPECT_DEATH(kasan::check(at(0), 4, false, 0, true), "halted: use-after-free");
}

TEST_F(KasanRuntimeTest, GlobalsGetRedzonesAndDescriptions) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    static const rt::detail::asan_global_location where{"drivers/foo.c", 7, 3};
    static const test_global<reloco::array<rt::detail::asan_global, 1>> globals;
    globals.get()[0] = rt::detail::asan_global{at(512), 10, 64, "g_table", "foo.o", 0, &where, 0};
    kasan::poison(at(512), 64, 0x11); // garbage the registration must replace
    kasan::register_globals(globals.get().data(), globals.get().size());
    EXPECT_EQ(shadow(512), 0);
    EXPECT_EQ(shadow(520), 2);
    EXPECT_EQ(shadow(528), rt::kasan_shadow::global_redzone);
    EXPECT_EQ(shadow(568), rt::kasan_shadow::global_redzone);
    EXPECT_EQ(shadow(576), 0);

    EXPECT_FALSE(kasan::check(at(520), 4, false, 0));
    ASSERT_EQ(reports.get().size(), 1U);
    const rt::kasan_report &r = reports.get()[0];
    EXPECT_EQ(r.bug, rt::kasan_bug::global_out_of_bounds);
    ASSERT_TRUE(r.has_global);
    EXPECT_EQ(r.global.address, at(512));
    EXPECT_EQ(r.global.size, 10U);
    EXPECT_NE(text(r).find("The buggy address belongs to the variable g_table+0xa/0xa (drivers/foo.c:7)"),
              std::string::npos)
        << text(r);

    kasan::unregister_globals(globals.get().data(), globals.get().size());
    rt::kasan_global_info info;
    EXPECT_FALSE(kasan::find_global(at(520), info));
  }
}

TEST_F(KasanRuntimeTest, AllocaRedzones) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::alloca_poison(at(1024), 13);
    EXPECT_EQ(shadow(1024 - 32), rt::kasan_shadow::alloca_left);
    EXPECT_EQ(shadow(1024 - 8), rt::kasan_shadow::alloca_left);
    EXPECT_EQ(shadow(1024), 0);
    EXPECT_EQ(shadow(1032), 5);
    EXPECT_EQ(shadow(1040), rt::kasan_shadow::alloca_right);
    EXPECT_EQ(shadow(1024 + 32 + 24), rt::kasan_shadow::alloca_right);
    EXPECT_EQ(shadow(1024 + 64), 0);
    EXPECT_FALSE(kasan::check(at(1024 - 1), 1, true, 0));
    EXPECT_FALSE(kasan::check(at(1037), 1, true, 0));
    ASSERT_EQ(reports.get().size(), 2U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::alloca_out_of_bounds);
    EXPECT_EQ(reports.get()[1].bug, rt::kasan_bug::alloca_out_of_bounds);

    kasan::allocas_unpoison(at(1024 - 32), at(1024 + 64));
    EXPECT_EQ(shadow(1024 - 32), 0);
    EXPECT_EQ(shadow(1040), 0);
  }
}

TEST_F(KasanRuntimeTest, CompilerSetShadowTakesShadowAddresses) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::set_shadow_range(kasan::shadow_address(at(2048)), 3, rt::kasan_shadow::stack_mid);
    EXPECT_EQ(shadow(2048), rt::kasan_shadow::stack_mid);
    EXPECT_EQ(shadow(2064), rt::kasan_shadow::stack_mid);
    EXPECT_EQ(shadow(2072), 0);
    EXPECT_FALSE(kasan::check(at(2050), 1, false, 0));
    ASSERT_EQ(reports.get().size(), 1U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::stack_out_of_bounds);
  }
}

TEST_F(KasanRuntimeTest, ReportTextHasLinuxLayout) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::on_alloc(at(1024 + 64), 20, 64);
    EXPECT_FALSE(kasan::check(at(1024 + 64 + 20), 4, false, 0xabc));
    ASSERT_EQ(reports.get().size(), 1U);
    const std::string t = text(reports.get()[0]);
    std::vector<std::string> lines;
    for (std::size_t start = 0; start <= t.size();) {
      const std::size_t nl = t.find('\n', start);
      lines.push_back(t.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
      if (nl == std::string::npos) {
        break;
      }
      start = nl + 1;
    }
    ASSERT_EQ(lines.size(), 9U) << t; // 3 header lines, 5 rows, 1 caret
    EXPECT_EQ(lines[0], "BUG: KASAN: slab-out-of-bounds at pc 0xabc");
    EXPECT_EQ(lines[1], "Read of size 4 at addr " + hex(at(1024 + 64 + 20), 0));
    EXPECT_EQ(lines[2], "Memory state around the buggy address:");
    // Rows of 128 bytes; the bad row (1024 + 64 is in the row starting at 1024) is the middle one, marked '>'.
    const std::size_t digits = sizeof(std::uintptr_t) * 2;
    EXPECT_EQ(lines[5][0], '>') << t;
    EXPECT_EQ(lines[5].substr(1, 2 + digits), hex(at(1024), static_cast<int>(digits))) << t;
    EXPECT_EQ(lines[5].size(), 1 + 2 + digits + 1 + 16 * 3);
    // The caret sits under the bad granule's shadow byte (granule 10 of the row: 1024 + 64 + 16 -> value 04).
    const std::size_t caret = lines[6].find('^');
    ASSERT_NE(caret, std::string::npos);
    EXPECT_EQ(lines[6].find_first_not_of(' '), caret);
    EXPECT_EQ(lines[5].substr(caret, 2), "04") << t;
    EXPECT_EQ(lines[5].substr(caret).substr(3, 2), "fc") << t;
  }
}

TEST_F(KasanRuntimeTest, DumpSkipsRowsWithoutShadow) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::poison(at(0), 8, rt::kasan_shadow::heap_free);
    EXPECT_FALSE(kasan::check(at(0), 1, false, 0));
    ASSERT_EQ(reports.get().size(), 1U);
    EXPECT_EQ(reports.get()[0].dump_valid, 0b11100); // the two rows before the arena.get() have no shadow
    EXPECT_EQ(reports.get()[0].dump_address, at(0) - 256);
  }
}

TEST_F(KasanRuntimeTest, PoisonRegionFollowsAsanPartialGranuleRules) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::poison_region(at(3), 10); // [3, 13): granule 0 keeps bytes 0-2; granule 8 has accessible bytes after 13
    EXPECT_EQ(shadow(0), 3);
    EXPECT_EQ(shadow(8), 0);
    kasan::poison_region(at(16), 20); // [16, 36): whole granules 16 and 24; granule 32 keeps bytes 36-39
    EXPECT_EQ(shadow(16), rt::kasan_shadow::user_poisoned);
    EXPECT_EQ(shadow(24), rt::kasan_shadow::user_poisoned);
    EXPECT_EQ(shadow(32), 0);
    EXPECT_TRUE(kasan::address_is_poisoned(at(16)));
    EXPECT_FALSE(kasan::address_is_poisoned(at(36)));
    EXPECT_EQ(kasan::region_is_poisoned(at(0), 64), at(3));
    EXPECT_EQ(kasan::region_is_poisoned(at(40), 8), 0U);

    EXPECT_FALSE(kasan::check(at(20), 4, false, 0));
    ASSERT_EQ(reports.get().size(), 1U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::use_after_poison);

    kasan::unpoison_region(at(16), 16);
    EXPECT_EQ(shadow(16), 0);
    EXPECT_EQ(shadow(24), 0);

    // Inside one granule whose tail is already inaccessible.
    kasan::on_alloc(at(128), 5, 16);
    kasan::poison_region(at(130), 3);
    EXPECT_EQ(shadow(128), 2);
    kasan::unpoison_region(at(128), 4);
    EXPECT_EQ(shadow(128), 4);
  }
}

TEST_F(KasanRuntimeTest, ContiguousContainerAnnotations) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    const std::uintptr_t beg = at(256);
    const std::uintptr_t end = at(256 + 64);
    kasan::annotate_container(beg, end, beg, end, beg, beg + 12); // capacity 64 bytes, size 12
    EXPECT_EQ(shadow(256), 0);
    EXPECT_EQ(shadow(264), 4);
    EXPECT_EQ(shadow(272), rt::kasan_shadow::container_overflow);
    EXPECT_EQ(shadow(312), rt::kasan_shadow::container_overflow);
    EXPECT_EQ(kasan::container_mismatch(beg, beg, beg + 12, end), 0U);
    EXPECT_EQ(kasan::container_mismatch(beg, beg, beg + 13, end), beg + 12);

    EXPECT_FALSE(kasan::check(beg + 12, 4, false, 0));
    ASSERT_EQ(reports.get().size(), 1U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::container_overflow);
    EXPECT_NE(text(reports.get()[0]).find("BUG: KASAN: container-overflow"), std::string::npos);

    kasan::annotate_container(beg, end, beg, beg + 12, beg, beg + 40); // grow
    EXPECT_EQ(shadow(264), 0);
    EXPECT_EQ(shadow(288), 0); // bytes 32-39: the last of the 40
    EXPECT_EQ(shadow(296), rt::kasan_shadow::container_overflow);
    kasan::annotate_container(beg, end, beg, beg + 40, beg, end); // full: everything accessible again
    EXPECT_EQ(kasan::region_is_poisoned(beg, 64), 0U);
  }
}

TEST_F(KasanRuntimeTest, DoubleEndedContainerAnnotations) {
  const std::uintptr_t beg = at(384);
  const std::uintptr_t end = at(384 + 64);
  kasan::annotate_container(beg, end, beg, end, beg + 20, beg + 40);
  EXPECT_EQ(shadow(384), rt::kasan_shadow::container_overflow);
  EXPECT_EQ(shadow(392), rt::kasan_shadow::container_overflow);
  EXPECT_EQ(shadow(400), 0); // holds the first element (from byte 404): accessible from its start
  EXPECT_EQ(shadow(416), 0);
  EXPECT_EQ(shadow(424), rt::kasan_shadow::container_overflow);
  EXPECT_EQ(kasan::container_mismatch(beg, beg + 20, beg + 40, end), 0U);
  EXPECT_NE(kasan::container_mismatch(beg, beg + 8, beg + 40, end), 0U);
}

TEST_F(KasanRuntimeTest, ContainerLeavesGranuleSharedWithAccessibleNeighbour) {
  // Storage [512, 532); bytes 532-535 belong to something else and are accessible.
  const std::uintptr_t beg = at(512);
  const std::uintptr_t end = at(532);
  kasan::annotate_container(beg, end, beg, end, beg, beg + 4);
  EXPECT_EQ(shadow(512), 4);
  EXPECT_EQ(shadow(520), rt::kasan_shadow::container_overflow);
  EXPECT_EQ(shadow(528), 0); // untouched
  EXPECT_EQ(kasan::container_mismatch(beg, beg, beg + 4, end), 0U);
}

TEST_F(KasanRuntimeTest, PointerPairsAcrossObjectsAreReported) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    kasan::on_alloc(at(640), 16, 32);
    kasan::on_alloc(at(672), 16, 32);
    kasan::check_pointer_pair(at(640), at(656), 0); // begin and one past the end of one object
    kasan::check_pointer_pair(at(648), at(644), 0);
    kasan::check_pointer_pair(0, at(644), 0); // null is never checked
    EXPECT_TRUE(reports.get().empty());
    kasan::check_pointer_pair(at(640), at(672), 0x77);
    ASSERT_EQ(reports.get().size(), 1U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::invalid_pointer_pair);
    EXPECT_EQ(reports.get()[0].first_bad, at(656));
    EXPECT_NE(text(reports.get()[0])
                  .find("Pointers " + hex(at(640), 0) + " and " + hex(at(672), 0) +
                        " are in different objects (inaccessible byte at " + hex(at(656), 0) + ")"),
              std::string::npos)
        << text(reports.get()[0]);
  }
}

#if defined(__linux__)
// Shadow mapped on demand, emulated with real mappings: the shadow of a (fake, never touched) 1 MiB memory range
// starts out as read-only zero pages, which map_shadow_page replaces with writable ones.
namespace mapped {
constexpr std::uintptr_t memory = 0x200000000000;
constexpr std::size_t memory_size = std::size_t{1} << 20;
constexpr std::size_t page = 4096;
constexpr std::size_t shadow_size = memory_size / rt::kasan_granule;
std::atomic<std::uintptr_t> shadow{0};
const test_global<std::set<std::uintptr_t>> backed;
std::atomic<std::size_t> maps{0};
std::atomic<std::size_t> unmaps{0};
std::atomic<std::uintptr_t> fail_page{0};

void *fixed(std::uintptr_t at, int prot) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    return mmap(reinterpret_cast<void *>(at), page, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  }
}

struct traits {
  static inline std::atomic<std::uintptr_t> shadow_offset{0}; // set per test: an atomic, not a `static mut`
  static constexpr bool multi_shot = true;
  static bool has_shadow(std::uintptr_t address, std::size_t size) noexcept {
    return address >= memory && size <= memory_size && address - memory <= memory_size - size;
  }
  static void report(const rt::kasan_report &r) noexcept {
    RELOCO_UNSAFE("only this thread uses the arena, its shadow and the report log") {
      reports.get().push_back(reloco::unsafe_unbound(r));
    }
  }
  static bool map_shadow_page(std::uintptr_t p) noexcept {
    RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
      if (p == fail_page) {
        return false;
      }
      if (backed.get().count(p) != 0) {
        return true;
      }
      ++maps;
      backed.get().insert(p);
      return fixed(p, PROT_READ | PROT_WRITE) != MAP_FAILED;
    }
  }
  static void unmap_shadow_page(std::uintptr_t p) noexcept {
    RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
      ++unmaps;
      backed.get().erase(p);
      static_cast<void>(fixed(p, PROT_READ));
    }
  }
};
using runtime = rt::kasan_runtime<traits>;
} // namespace mapped

class KasanShadowMappingTest : public ::testing::Test {
protected:
  void SetUp() override {
    RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
      void *area = mmap(nullptr, mapped::shadow_size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      ASSERT_NE(area, MAP_FAILED);
      mapped::shadow = reinterpret_cast<std::uintptr_t>(area);
      mapped::traits::shadow_offset = mapped::shadow - (mapped::memory >> 3);
      mapped::backed.get().clear();
      mapped::maps = 0;
      mapped::unmaps = 0;
      mapped::fail_page = 0;
      reports.get().clear();
    }
  }
  void TearDown() override {
    RELOCO_UNSAFE("only this thread uses the arena, its shadow and the report log") {
      munmap(reinterpret_cast<void *>(mapped::shadow.load()), mapped::shadow_size);
    }
  }

  static std::uintptr_t at(std::size_t offset) { return mapped::memory + offset; }
  static std::uintptr_t shadow_page(std::size_t index) { return mapped::shadow + index * mapped::page; }
};

TEST_F(KasanShadowMappingTest, ShadowPageRanges) {
  // One 4 KiB shadow page describes 32 KiB of memory.
  auto all = mapped::runtime::shadow_pages(at(60000), 80000);
  EXPECT_EQ(all.begin, shadow_page(1));
  EXPECT_EQ(all.end, shadow_page(5));
  auto mine = mapped::runtime::exclusive_shadow_pages(at(60000), 80000);
  EXPECT_EQ(mine.begin, shadow_page(2));
  EXPECT_EQ(mine.end, shadow_page(4));
  EXPECT_TRUE(mapped::runtime::exclusive_shadow_pages(at(100), 32768).empty());
  EXPECT_TRUE(mapped::runtime::shadow_pages(at(0), 0).empty());
}

TEST_F(KasanShadowMappingTest, ZeroPageShadowReadsAccessibleAndUnpoisonIsANoOp) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    EXPECT_TRUE(mapped::runtime::check(at(4096), 64, false, 0));
    mapped::runtime::unpoison(at(4096), 4096); // would fault if it wrote to the read-only page
    mapped::runtime::on_alloc(at(8192), 64, 64);
    EXPECT_TRUE(reports.get().empty());
    EXPECT_EQ(mapped::maps, 0U);
  }
}

TEST_F(KasanShadowMappingTest, PoisoningZeroPageShadowFaults) {
  EXPECT_DEATH(mapped::runtime::poison(at(4096), 64, rt::kasan_shadow::heap_free), "");
}

TEST_F(KasanShadowMappingTest, PopulateMapsEachShadowPageOnceAndFillsOnlyTheRange) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    ASSERT_TRUE(mapped::runtime::populate(at(65536), 40000, rt::kasan_shadow::page_free));
    EXPECT_EQ(mapped::maps, 2U); // shadow pages 2 and 3
    EXPECT_FALSE(mapped::runtime::check(at(65536), 1, false, 0));
    EXPECT_FALSE(mapped::runtime::check(at(105528), 8, false, 0));
    EXPECT_TRUE(mapped::runtime::check(at(65528), 8, false, 0));  // just before: same shadow page, still zero
    EXPECT_TRUE(mapped::runtime::check(at(105536), 8, false, 0)); // just after
    ASSERT_EQ(reports.get().size(), 2U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::use_after_free);

    // A neighbour sharing shadow page 3 maps nothing new.
    ASSERT_TRUE(mapped::runtime::populate(at(105536), 1000));
    EXPECT_EQ(mapped::maps, 2U);
    // Real shadow can now be poisoned and unpoisoned like any other.
    mapped::runtime::on_alloc(at(65536), 20, 64);
    EXPECT_TRUE(mapped::runtime::check(at(65536), 20, false, 0));
    EXPECT_FALSE(mapped::runtime::check(at(65556), 1, false, 0));
    EXPECT_EQ(reports.get().back().bug, rt::kasan_bug::heap_out_of_bounds);
  }
}

TEST_F(KasanShadowMappingTest, ReleaseReturnsExclusivePagesAndPoisonsSharedEdges) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    ASSERT_TRUE(mapped::runtime::populate(at(60000), 80000));
    EXPECT_EQ(mapped::maps, 4U); // shadow pages 1-4
    mapped::runtime::release(at(60000), 80000);
    EXPECT_EQ(mapped::unmaps, 2U); // pages 2 and 3 describe nothing but this range
    EXPECT_EQ(mapped::backed.get(), (std::set<std::uintptr_t>{shadow_page(1), shadow_page(4)}));
    EXPECT_FALSE(mapped::runtime::check(at(60000), 8, false, 0));  // shared edge page: poisoned
    EXPECT_FALSE(mapped::runtime::check(at(131072), 8, false, 0)); // other shared edge
    EXPECT_TRUE(mapped::runtime::check(at(100000), 8, false, 0));  // back on the zero page
    EXPECT_TRUE(mapped::runtime::check(at(59992), 8, false, 0));   // neighbour on the edge page untouched
    EXPECT_TRUE(mapped::runtime::check(at(140000), 8, false, 0));
    ASSERT_EQ(reports.get().size(), 2U);
    EXPECT_EQ(reports.get()[0].bug, rt::kasan_bug::use_after_free);

    // Populating again maps fresh, zeroed pages.
    ASSERT_TRUE(mapped::runtime::populate(at(65536), 65536, rt::kasan_shadow::page_free));
    EXPECT_EQ(mapped::maps, 6U);
    mapped::runtime::release(at(65536), 65536);
    EXPECT_EQ(mapped::unmaps, 4U);
  }
}

TEST_F(KasanShadowMappingTest, PopulateReportsMappingFailure) {
  mapped::fail_page = shadow_page(3);
  EXPECT_FALSE(mapped::runtime::populate(at(65536), 65536, rt::kasan_shadow::page_free));
  EXPECT_EQ(mapped::maps, 1U);                                         // page 2 stays mapped, as documented
  EXPECT_FALSE(mapped::runtime::populate(at(mapped::memory_size), 8)); // outside the tracked range
}
#endif

class KasanQuarantineTest : public ::testing::Test {};

TEST_F(KasanQuarantineTest, EvictsOldestByCountAndBytes) {
  RELOCO_UNSAFE("only this thread uses the arena.get(), its shadow and the report log") {
    rt::kasan_quarantine<3> q(100);
    const test_cell<std::vector<std::uintptr_t>> released{};
    auto release = [&released](rt::kasan_quarantine<3>::entry e) noexcept { released->push_back(e.address); };
    q.push({1, 10}, release);
    q.push({2, 10}, release);
    q.push({3, 10}, release);
    EXPECT_TRUE(released->empty());
    q.push({4, 10}, release); // over the count
    ASSERT_EQ(released->size(), 1U);
    EXPECT_EQ((*released)[0], 1U);
    q.push({5, 85}, release); // over the byte budget: 2 and 3 must go
    EXPECT_EQ(*released, (std::vector<std::uintptr_t>{1, 2, 3}));
    EXPECT_EQ(q.size(), 2U);
    EXPECT_EQ(q.bytes(), 95U);
    q.push({6, 200}, release); // larger than the budget: everything else goes, it stays
    EXPECT_EQ(q.size(), 1U);
    q.drain(release);
    EXPECT_EQ(*released, (std::vector<std::uintptr_t>{1, 2, 3, 4, 5, 6}));
    EXPECT_EQ(q.size(), 0U);
    EXPECT_EQ(q.bytes(), 0U);
  }
}

} // namespace
