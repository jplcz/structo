// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Compiled with -fsanitize=undefined and linked against tests/runtime/ubsan_handlers.cpp instead of the compiler's
// UBSan runtime: real instrumented code reaching structo's handlers.

#include "runtime/ubsan_test_hooks.hpp"

#include <gtest/gtest.h>

#include <climits>
#include <string>

namespace {

// Read through volatile so the compiler cannot fold the checks away.
const volatile int int_max = INT_MAX;
const volatile int shift_by = 40;
const volatile int index_past = 5;

int add_one(int v) { return v + 1; }
int shift_one() { return 1 << shift_by; }
// -fsanitize=bounds only checks built-in arrays, so this deliberately uses one.
int read_past() {
  RELOCO_UNSAFE("deliberately read past: the bounds check under test catches it") int raw[4] = {1, 2, 3, 4};
  RELOCO_UNSAFE("deliberately out of bounds: the check under test reports it before the read") {
    return raw[index_past];
  }
}

class UbsanIntegrationTest : public ::testing::Test {
protected:
  void SetUp() override {
    ubsan_test::clear_log();
    ubsan_test::reports.enable();
  }
  static std::string log() { return ubsan_test::log(); }
};

TEST_F(UbsanIntegrationTest, InstrumentedOverflowReachesTraits) {
  volatile int r = add_one(int_max);
  static_cast<void>(r);
  EXPECT_NE(log().find(": runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in type 'int'"),
            std::string::npos)
      << log();
  EXPECT_NE(log().find("test_ubsan_runtime_integration.cpp:"), std::string::npos) << log();
}

TEST_F(UbsanIntegrationTest, ShiftAndBoundsChecks) {
  volatile int a = shift_one();
  volatile int b = read_past();
  static_cast<void>(a);
  static_cast<void>(b);
  EXPECT_NE(log().find("shift exponent 40 is too large for 32-bit type 'int'"), std::string::npos) << log();
  EXPECT_NE(log().find("index 5 out of bounds for type 'int"), std::string::npos) << log();
}

// One call site for the repeated overflow: a loop body could be unrolled into several sites, each reported once.
#if defined(__clang__)
__attribute__((noinline))
#else
__attribute__((noipa))
#endif
int times_three(volatile int &x) {
  return x * 3;
}

TEST_F(UbsanIntegrationTest, DisabledReportsAreDeferredNotLost) {
  ubsan_test::reports.disable();
  volatile int x = int_max;
  volatile int r = x * 2; // first hit while disabled
  EXPECT_TRUE(log().empty()) << log();
  ubsan_test::reports.enable();
  for (int i = 0; i < 3; ++i) {
    r = times_three(x); // reported once
  }
  static_cast<void>(r);
  EXPECT_NE(log().find("2147483647 * 3"), std::string::npos) << log();
  EXPECT_EQ(log().find("2147483647 * 3", log().find("2147483647 * 3") + 1), std::string::npos) << log();
}

struct Base {
  virtual ~Base() = default;
  virtual int value() const { return 1; }
};
struct Derived : Base {
  int value() const override { return 2; }
  int extra = 3;
};
struct Unrelated {
  virtual ~Unrelated() = default;
  virtual int other() const { return 4; }
};

__attribute__((noinline)) int call_value(const Base &b) { return b.value(); }
__attribute__((noinline)) int read_extra(const Base &b) {
  RELOCO_UNSAFE("deliberately unchecked: the vptr check under test reports a wrong dynamic type") {
    return static_cast<const Derived *>(&b)->extra; // a pointer downcast: GCC checks it as a downcast
  }
}

TEST_F(UbsanIntegrationTest, VptrCheckAcceptsCorrectTypesSilently) {
  Derived derived;
  Base base;
  int sum = 0;
  for (int i = 0; i < 300; ++i) { // well past the compiler's 128-entry inline cache
    sum += call_value(derived) + call_value(base) + read_extra(derived);
  }
  EXPECT_EQ(sum, 300 * 6);
  EXPECT_TRUE(log().empty()) << log();
}

TEST_F(UbsanIntegrationTest, VptrCheckReportsWrongDynamicType) {
  Base base;
  Unrelated unrelated;
  volatile int r = read_extra(base);
  RELOCO_UNSAFE("deliberately the wrong type: the vptr check under test reports it before the call") {
    const void *raw = &unrelated; // through void*: GCC's -Wstrict-aliasing rejects the direct pun
    r = call_value(*static_cast<const Base *>(raw));
  }
  static_cast<void>(r);
  EXPECT_NE(log().find("downcast of address 0x"), std::string::npos) << log();
  EXPECT_NE(log().find("which does not point to an object of type"), std::string::npos) << log();
  EXPECT_NE(log().find("member call on address 0x"), std::string::npos) << log();
  EXPECT_NE(log().find("Unrelated'"), std::string::npos) << log();
}

[[noreturn]] void unreachable_path() {
  RELOCO_UNSAFE("deliberately reached: the runtime under test halts on it") { __builtin_unreachable(); }
}

// EXPECT_DEATH expands to gtest-internal fprintf/pointer code.
TEST_F(UbsanIntegrationTest, UnreachableHaltsEvenWhenDisabled) {
  EXPECT_DEATH(
      {
        ubsan_test::reports.disable();
        unreachable_path();
      },
      "");
}

} // namespace
