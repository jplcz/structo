// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Drives structo::rt::ubsan_runtime<Traits> directly with hand-built check records. The extern "C" handlers are
// deliberately not defined here: this binary may itself run under a real UBSan runtime.

#include <gtest/gtest.h>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <structo/runtime/stack_protector.hpp>
#include <structo/runtime/ubsan.hpp>

#include <reloco/guarded_mutex.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <typeinfo>

namespace {

namespace rt = structo::rt;
namespace d = structo::rt::detail;

/** @brief A type descriptor with room for its name (the ABI struct declares a one-element array). */
struct type_desc {
  std::uint16_t kind;
  std::uint16_t info;
  RELOCO_UNSAFE("the ABI's trailing name, with room for the test names; make_type NUL-terminates it")
  char name[24];
};

const d::ubsan_type_descriptor *as_desc(const type_desc &t RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("type_desc lays out the descriptor's fields, its name running on in the array") {
    return reinterpret_cast<const d::ubsan_type_descriptor *>(&t);
  }
}

type_desc make_type(std::uint16_t kind, std::uint16_t info, const char *name) noexcept {
  type_desc t{kind, info, {}};
  RELOCO_UNSAFE("name is NUL-terminated; the copy stops before the array's last byte, which stays NUL") {
    std::strncpy(t.name, name, sizeof(t.name) - 1);
  }
  return t;
}

const type_desc int_type = make_type(0, (5U << 1) | 1U, "'int'");
const type_desc uint_type = make_type(0, 5U << 1, "'unsigned int'");
const type_desc i64_type = make_type(0, (6U << 1) | 1U, "'long long'");
const type_desc i128_type = make_type(0, (7U << 1) | 1U, "'__int128'");
const type_desc double_type = make_type(1, 64, "'double'");
const type_desc array_type = make_type(0xFFFF, 0, "'int[4]'");

constexpr const char *test_file = "kernel/sched.cpp";

struct recorder_state {
  std::string last;
  int reports = 0;
  bool enabled_flag = true;
  rt::ubsan_report last_report{};
};
// The traits are stateless, so what they record lives in one static: behind a lock, as Rust's `static M: Mutex<_>`.
const reloco::guarded_mutex<recorder_state> recorder;

void append(std::string &out, reloco::string_view sv) noexcept { out += sv.to_std(); }

/** @brief Report-only traits: no halt(), no enabled(). Fatal paths would trap, so tests only drive recoverable ones. */
struct basic_traits {
  static void report(const rt::ubsan_report &r) noexcept {
    RELOCO_UNSAFE("only this thread runs the handlers") {
      auto rec = recorder.lock();
      rec->last.clear();
      microfmt::format_to(microfmt::sink::to<&append>(rec->last), "{}", r);
      rec->last_report = reloco::unsafe_unbound(r); // the strings are the handlers' own static data
      ++rec->reports;
    }
  }
};

/** @brief Adds the optional enabled() gate. */
struct gated_traits : basic_traits {
  static bool enabled() noexcept {
    RELOCO_UNSAFE("only this thread runs the handlers") { return recorder.lock()->enabled_flag; }
  }
};

static_assert(!d::ubsan_has_enabled<basic_traits>::value);
static_assert(d::ubsan_has_enabled<gated_traits>::value);
static_assert(!d::ubsan_has_halt<basic_traits>::value);

class UbsanRuntimeTest : public ::testing::Test {
protected:
  void SetUp() override {
    RELOCO_UNSAFE("only this thread runs the handlers") { *recorder.lock() = recorder_state{}; }
  }

  static d::ubsan_raw_location loc(std::uint32_t line, std::uint32_t column) noexcept {
    RELOCO_UNSAFE("test_file is a static NUL-terminated string, as the compiler's file names are") {
      return d::ubsan_raw_location{test_file, line, column};
    }
  }

  using runtime = rt::ubsan_runtime<basic_traits>;
};

TEST_F(UbsanRuntimeTest, SignedAddOverflowMatchesCompilerRtWording) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_overflow_data data{loc(12, 7), as_desc(int_type)};
    runtime::add_overflow(&data, 2147483647U, 1U, false, 0x1234);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:12:7: runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in "
              "type 'int'");
    EXPECT_EQ(recorder.lock()->last_report.check, rt::ubsan_check::add_overflow);
    EXPECT_EQ(recorder.lock()->last_report.location.line, 12U);
    EXPECT_EQ(recorder.lock()->last_report.return_address, 0x1234U);
    EXPECT_FALSE(recorder.lock()->last_report.fatal);
  }
}

TEST_F(UbsanRuntimeTest, NegativeInlineValuesAreSignExtended) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_overflow_data data{loc(1, 1), as_desc(int_type)};
    runtime::sub_overflow(&data, static_cast<std::uint32_t>(-2147483647 - 1), 1U, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:1:1: runtime error: signed integer overflow: -2147483648 - 1 cannot be "
              "represented in type 'int'");
  }
}

TEST_F(UbsanRuntimeTest, UnsignedOverflowSaysUnsigned) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_overflow_data data{loc(1, 2), as_desc(uint_type)};
    runtime::mul_overflow(&data, 4000000000U, 2U, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:1:2: runtime error: unsigned integer overflow: 4000000000 * 2 cannot be "
              "represented in type 'unsigned int'");
  }
}

TEST_F(UbsanRuntimeTest, RepeatedLocationIsReportedOnce) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_overflow_data data{loc(5, 9), as_desc(int_type)};
    runtime::add_overflow(&data, 1, 2, false, 0);
    runtime::add_overflow(&data, 1, 2, false, 0);
    EXPECT_EQ(recorder.lock()->reports, 1);
  }
}

TEST_F(UbsanRuntimeTest, SixtyFourBitValuesAreReadThroughThePointerOn32BitTargets) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    std::int64_t lhs = INT64_MAX;
    std::int64_t rhs = 1;
    std::uintptr_t lhs_handle = 0;
    std::uintptr_t rhs_handle = 0;
    if constexpr (sizeof(std::uintptr_t) >= 8) {
      lhs_handle = static_cast<std::uintptr_t>(lhs);
      rhs_handle = static_cast<std::uintptr_t>(rhs);
    } else {
      lhs_handle = reinterpret_cast<std::uintptr_t>(&lhs);
      rhs_handle = reinterpret_cast<std::uintptr_t>(&rhs);
    }
    d::ubsan_overflow_data data{loc(2, 3), as_desc(i64_type)};
    runtime::add_overflow(&data, lhs_handle, rhs_handle, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:2:3: runtime error: signed integer overflow: 9223372036854775807 + 1 "
              "cannot be represented in type 'long long'");
  }
}

TEST_F(UbsanRuntimeTest, WideInt128ValuesFallBackToHex) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    reloco::array<std::uint64_t, 2> big{};
    reloco::array<std::uint64_t, 2> small{};
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    big = {0x1, 0xfffffffffffffffcULL};
    small = {0, 3};
#else
    big = {0xfffffffffffffffcULL, 0x1};
    small = {3, 0};
#endif
    d::ubsan_overflow_data data{loc(3, 4), as_desc(i128_type)};
    runtime::mul_overflow(&data, reinterpret_cast<std::uintptr_t>(big.data()),
                          reinterpret_cast<std::uintptr_t>(small.data()), false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:3:4: runtime error: signed integer overflow: 0x1fffffffffffffffc * 3 "
              "cannot be represented in type '__int128'");
  }
}

TEST_F(UbsanRuntimeTest, DivisionByZeroAndByMinusOne) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_overflow_data zero{loc(4, 1), as_desc(int_type)};
    runtime::divrem_overflow(&zero, 7, 0, false, 0);
    EXPECT_EQ(recorder.lock()->last, "kernel/sched.cpp:4:1: runtime error: division by zero");

    d::ubsan_overflow_data minus_one{loc(4, 2), as_desc(int_type)};
    runtime::divrem_overflow(&minus_one, static_cast<std::uint32_t>(INT32_MIN), static_cast<std::uint32_t>(-1), false,
                             0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:4:2: runtime error: division of -2147483648 by -1 cannot be represented "
              "in type 'int'");
  }
}

TEST_F(UbsanRuntimeTest, ShiftMessages) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_shift_data too_large{loc(6, 1), as_desc(int_type), as_desc(int_type)};
    runtime::shift_out_of_bounds(&too_large, 1, 40, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:6:1: runtime error: shift exponent 40 is too large for 32-bit type 'int'");

    d::ubsan_shift_data negative{loc(6, 2), as_desc(int_type), as_desc(int_type)};
    runtime::shift_out_of_bounds(&negative, 1, static_cast<std::uint32_t>(-1), false, 0);
    EXPECT_EQ(recorder.lock()->last, "kernel/sched.cpp:6:2: runtime error: shift exponent -1 is negative");

    d::ubsan_shift_data negative_lhs{loc(6, 3), as_desc(int_type), as_desc(int_type)};
    runtime::shift_out_of_bounds(&negative_lhs, static_cast<std::uint32_t>(-1), 1, false, 0);
    EXPECT_EQ(recorder.lock()->last, "kernel/sched.cpp:6:3: runtime error: left shift of negative value -1");

    d::ubsan_shift_data overflow{loc(6, 4), as_desc(int_type), as_desc(int_type)};
    runtime::shift_out_of_bounds(&overflow, 2147483647U, 2, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:6:4: runtime error: left shift of 2147483647 by 2 places cannot be "
              "represented in type 'int'");
  }
}

TEST_F(UbsanRuntimeTest, IndexOutOfBounds) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_out_of_bounds_data data{loc(7, 5), as_desc(array_type), as_desc(int_type)};
    runtime::out_of_bounds(&data, 5, false, 0);
    EXPECT_EQ(recorder.lock()->last, "kernel/sched.cpp:7:5: runtime error: index 5 out of bounds for type 'int[4]'");
  }
}

TEST_F(UbsanRuntimeTest, TypeMismatchNullMisalignedAndInsufficientSpace) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_type_mismatch_data null_load{loc(8, 1), as_desc(int_type), 2, 0};
    runtime::type_mismatch(&null_load, 0, false, 0);
    EXPECT_EQ(recorder.lock()->last, "kernel/sched.cpp:8:1: runtime error: load of null pointer of type 'int'");

    d::ubsan_type_mismatch_data misaligned{loc(8, 2), as_desc(int_type), 2, 1};
    runtime::type_mismatch(&misaligned, 0x1001, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:8:2: runtime error: store to misaligned address 0x1001 for type 'int', "
              "which requires 4 byte alignment");

    d::ubsan_type_mismatch_data small{loc(8, 3), as_desc(int_type), 2, 3};
    runtime::type_mismatch(&small, 0x1000, false, 0);
    EXPECT_EQ(recorder.lock()->last, "kernel/sched.cpp:8:3: runtime error: member access within address 0x1000 with "
                                     "insufficient space for an object of type 'int'");
  }
}

TEST_F(UbsanRuntimeTest, PointerOverflowVariants) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_location_data a{loc(9, 1)};
    runtime::pointer_overflow(&a, 0, 0, false, 0);
    EXPECT_EQ(recorder.lock()->last, "kernel/sched.cpp:9:1: runtime error: applying zero offset to null pointer");

    d::ubsan_location_data b{loc(9, 2)};
    runtime::pointer_overflow(&b, 0xfffffff0U, 0x10, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:9:2: runtime error: pointer index expression with base 0xfffffff0 overflowed to 0x10");
  }
}

TEST_F(UbsanRuntimeTest, FloatValuesArePrintedAsBits) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_float_cast_data data{loc(10, 1), as_desc(double_type), as_desc(int_type)};
    const std::uint64_t bits = 0x4415af1d78b58c40ULL; // 1e20
    std::uintptr_t handle = 0;
    if constexpr (sizeof(std::uintptr_t) >= 8) {
      handle = static_cast<std::uintptr_t>(bits);
    } else {
      handle = reinterpret_cast<std::uintptr_t>(&bits);
    }
    runtime::float_cast_overflow(&data, handle, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:10:1: runtime error: 0x4415af1d78b58c40 (bits of a 64-bit float) is "
              "outside the range of representable values of type 'int'");
  }
}

TEST_F(UbsanRuntimeTest, ImplicitConversionAndInvalidValues) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    const type_desc uchar_type = make_type(0, 3U << 1, "'unsigned char'");
    d::ubsan_implicit_conversion_data conv{loc(11, 1), as_desc(int_type), as_desc(uchar_type), 1, 0};
    runtime::implicit_conversion(&conv, 300, 44, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:11:1: runtime error: implicit conversion from type 'int' of value 300 to "
              "type 'unsigned char' changed the value to 44 (truncation)");

    const type_desc bool_type = make_type(0, 3U << 1, "'bool'");
    d::ubsan_typed_data invalid{loc(11, 2), as_desc(bool_type)};
    runtime::load_invalid_value(&invalid, 7, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:11:2: runtime error: load of value 7, which is not a valid value for type 'bool'");
  }
}

TEST_F(UbsanRuntimeTest, NonnullArgumentAndReturn) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_nonnull_arg_data arg{loc(12, 1), loc(1, 1), 2};
    runtime::nonnull_arg(&arg, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:12:1: runtime error: null pointer passed as argument 2, which is declared to never be "
              "null");

    d::ubsan_nonnull_return_data ret{loc(1, 1)};
    d::ubsan_raw_location at = loc(12, 9);
    runtime::nonnull_return(&ret, &at, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:12:9: runtime error: null pointer returned from function declared to "
              "never return null");
  }
}

TEST_F(UbsanRuntimeTest, InvalidBuiltin) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    d::ubsan_invalid_builtin_data data{loc(13, 1), 1};
    runtime::invalid_builtin(&data, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:13:1: runtime error: passing zero to clz(), which is not a valid argument");
  }
}

TEST_F(UbsanRuntimeTest, AlignmentAssumptionsNameWhereTheyWereMade) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    const type_desc ptr_type = make_type(0xFFFF, 0, "'char *'");
    d::ubsan_alignment_assumption_data data{loc(15, 1), loc(14, 2), as_desc(ptr_type)};
    runtime::alignment_assumption(&data, 0x1001, 32, 0, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:15:1: runtime error: assumption of 32 byte alignment for pointer of type "
              "'char *' failed: address 0x1001 (assumption specified at kernel/sched.cpp:14:2)");

    d::ubsan_return_alignment_assumption_data ret{loc(2, 16), as_desc(ptr_type)};
    d::ubsan_raw_location at = loc(2, 58);
    runtime::return_alignment_assumption(&ret, &at, 0x1001, 64, 8, false, 0);
    EXPECT_EQ(recorder.lock()->last,
              "kernel/sched.cpp:2:58: runtime error: assumption of 64 byte alignment (with offset of 8 "
              "byte) for pointer of type 'char *' failed: address 0x1001 (assumption specified at "
              "kernel/sched.cpp:2:16)");
  }
}

TEST_F(UbsanRuntimeTest, LocalBoundsHasNoLocationSoItNamesTheAddress) {
  RELOCO_UNSAFE("only this thread runs the handlers") {
    runtime::local_out_of_bounds(false, 0x4242);
    runtime::local_out_of_bounds(false, 0x4242);
    EXPECT_EQ(recorder.lock()->last, "runtime error: access out of bounds at pc 0x4242");
    EXPECT_EQ(recorder.lock()->reports, 2); // nothing to de-duplicate on
  }
}

TEST_F(UbsanRuntimeTest, MinimalRuntimeReportsCheckAndAddress) {
  RELOCO_UNSAFE("only this thread runs the handlers") {
    runtime::minimal(rt::ubsan_check::shift_out_of_bounds, false, 0xabc);
    EXPECT_EQ(recorder.lock()->last, "runtime error: shift-out-of-bounds at pc 0xabc");
    EXPECT_TRUE(recorder.lock()->last_report.minimal);
  }
}

TEST_F(UbsanRuntimeTest, DisabledTraitsSkipReportsWithoutClaimingTheLocation) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    using gated = rt::ubsan_runtime<gated_traits>;
    d::ubsan_overflow_data data{loc(14, 3), as_desc(int_type)};
    recorder.lock()->enabled_flag = false;
    gated::add_overflow(&data, 1, 2, false, 0);
    gated::minimal(rt::ubsan_check::add_overflow, false, 0);
    EXPECT_EQ(recorder.lock()->reports, 0);
    EXPECT_EQ(data.loc.column, 3U); // not claimed: it reports once enabled

    recorder.lock()->enabled_flag = true;
    gated::add_overflow(&data, 1, 2, false, 0);
    EXPECT_EQ(recorder.lock()->reports, 1);
    EXPECT_EQ(recorder.lock()->last_report.location.column, 3U);
  }
}

TEST_F(UbsanRuntimeTest, SwitchIsConstantInitializedAndToggles) {
  static constexpr rt::ubsan_switch off_switch{};
  static_cast<void>(off_switch);
  rt::ubsan_switch s;
  EXPECT_FALSE(s.enabled());
  s.enable();
  EXPECT_TRUE(s.enabled());
  s.disable();
  EXPECT_FALSE(s.enabled());
  rt::ubsan_switch on(true);
  EXPECT_TRUE(on.enabled());
}

TEST_F(UbsanRuntimeTest, CheckNamesMatchMinimalRuntimeSpelling) {
  EXPECT_EQ(rt::ubsan_check_name(rt::ubsan_check::add_overflow), microfmt::string_view("add-overflow"));
  EXPECT_EQ(rt::ubsan_check_name(rt::ubsan_check::vla_bound_not_positive),
            microfmt::string_view("vla-bound-not-positive"));
}

// -fsanitize=vptr's RTTI walk, on real objects (this binary has RTTI).
namespace vptr {
struct Base {
  virtual ~Base() = default;
  int b = 0;
};
struct Derived : Base {
  int d = 0;
};
struct Other {
  virtual ~Other() = default;
};
struct First {
  virtual ~First() = default;
  long f = 0;
};
struct Multi : First, Base {};
struct Virtual : virtual Base {};
} // namespace vptr

struct unreadable_traits : basic_traits {
  static bool readable(std::uintptr_t, std::size_t) noexcept { return false; }
};

class UbsanVptrTest : public ::testing::Test {
protected:
  template <typename T> static std::uintptr_t addr(const T &object) noexcept {
    return reinterpret_cast<std::uintptr_t>(&object);
  }
  template <typename T>
  RELOCO_UNSAFE("callers pass the address of a live object whose first word is readable")
  static bool matches(std::uintptr_t object) noexcept {
    RELOCO_UNSAFE("the caller upholds this function's contract, stated on it") {
      return d::ubsan_dynamic_type_matches<basic_traits>(object, &typeid(T));
    }
  }
};

TEST_F(UbsanVptrTest, AcceptsTheTypeAndItsBases) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    vptr::Derived derived;
    EXPECT_TRUE(matches<vptr::Derived>(addr(derived)));
    EXPECT_TRUE(matches<vptr::Base>(addr(derived)));

    vptr::Multi multi;
    const vptr::Base &second = multi;
    EXPECT_TRUE(matches<vptr::Base>(addr(second)));
    EXPECT_TRUE(matches<vptr::Multi>(addr(multi)));

    vptr::Virtual with_virtual_base;
    EXPECT_TRUE(matches<vptr::Base>(addr(static_cast<const vptr::Base &>(with_virtual_base))));
  }
}

TEST_F(UbsanVptrTest, RejectsWrongDynamicTypes) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    vptr::Base base;
    vptr::Other other;
    vptr::Multi multi;
    EXPECT_FALSE(matches<vptr::Derived>(addr(base)));
    EXPECT_FALSE(matches<vptr::Base>(addr(other)));
    EXPECT_FALSE(matches<vptr::Base>(addr(static_cast<const vptr::First &>(multi)))); // wrong subobject
  }
}

TEST_F(UbsanVptrTest, DescribesWhatTheObjectReallyIs) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    vptr::Multi multi;
    const vptr::Base &second = multi;
    const d::ubsan_dynamic_type whole = d::ubsan_dynamic_type_of<basic_traits>(addr(multi));
    const d::ubsan_dynamic_type part = d::ubsan_dynamic_type_of<basic_traits>(addr(second));
    // RTTI names of internal-linkage types carry GCC's `*` marker, which typeid().name() strips.
    const auto unmarked = [](const char *name) noexcept {
      microfmt::string_view v(name);
      return !v.empty() && v[0] == '*' ? v.substr(1) : v;
    };
    EXPECT_EQ(unmarked(whole.most_derived), microfmt::string_view(typeid(vptr::Multi).name()));
    EXPECT_EQ(whole.offset, 0);
    EXPECT_EQ(unmarked(part.most_derived), microfmt::string_view(typeid(vptr::Multi).name()));
    EXPECT_EQ(part.offset, static_cast<std::intptr_t>(addr(second) - addr(multi)));
  }
}

TEST_F(UbsanVptrTest, NullVptrAndUnreadableMemoryAreInvalid) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    const std::uintptr_t zero_vptr = 0;
    EXPECT_FALSE(matches<vptr::Base>(addr(zero_vptr)));
    EXPECT_EQ(d::ubsan_dynamic_type_of<basic_traits>(addr(zero_vptr)).most_derived, nullptr);

    vptr::Derived derived;
    EXPECT_FALSE((d::ubsan_dynamic_type_matches<unreadable_traits>(addr(derived), &typeid(vptr::Derived))));
  }
}

TEST_F(UbsanVptrTest, ReportNamesBothTypes) {
  RELOCO_UNSAFE("drives the handlers as the compiler's instrumentation does: each record, value handle and object "
                "outlives the call") {
    const type_desc static_type = make_type(0xFFFF, 0, "'vptr::Derived'");
    d::ubsan_dynamic_type_cache_miss_data data{d::ubsan_raw_location{test_file, 20, 5}, as_desc(static_type),
                                               &typeid(vptr::Derived), 6};
    rt::ubsan_report r{};
    r.check = rt::ubsan_check::dynamic_type_mismatch;
    r.location = rt::ubsan_location{test_file, 20, 5};
    const auto payload = [&data](reloco::array<std::uintptr_t, 3> values) {
      RELOCO_UNSAFE("data is a dynamic_type_mismatch record and the name a static mangled name, both alive for the "
                    "test") {
        return d::ubsan_payload(rt::ubsan_check::dynamic_type_mismatch, &data, values);
      }
    };
    r.payload = payload({0x1000, reinterpret_cast<std::uintptr_t>(typeid(vptr::Base).name()), 0});
    basic_traits::report(r);
    const bool demangled = recorder.lock()->last.find("'(anonymous namespace)::vptr::Base'") != std::string::npos;
    const bool raw = recorder.lock()->last.find(typeid(vptr::Base).name()) != std::string::npos;
    EXPECT_TRUE(demangled || raw) << recorder.lock()->last;
    EXPECT_EQ(
        recorder.lock()->last.rfind("kernel/sched.cpp:20:5: runtime error: downcast of address 0x1000 which does not "
                                    "point to an object of type 'vptr::Derived'; object is of type '",
                                    0),
        0U)
        << recorder.lock()->last;

    r.payload = payload({0x1000, reinterpret_cast<std::uintptr_t>(typeid(vptr::Base).name()),
                         static_cast<std::uintptr_t>(std::intptr_t{16})});
    basic_traits::report(r);
    EXPECT_NE(recorder.lock()->last.find("; object is base class subobject at offset 16 within object of type '"),
              std::string::npos)
        << recorder.lock()->last;

    r.payload = payload({0x1000, 0, 0});
    basic_traits::report(r);
    EXPECT_NE(recorder.lock()->last.find("; object has invalid vptr"), std::string::npos) << recorder.lock()->last;
  }
}

class StackGuardTest : public ::testing::Test {};

TEST_F(StackGuardTest, GuardFromEntropyHasZeroTerminatorByteAndIsNeverZero) {
  for (std::uint64_t seed : {0ULL, 1ULL, 0xdeadbeefULL, ~0ULL}) {
    const std::uintptr_t g = rt::stack_guard_from_entropy(seed);
    EXPECT_NE(g, 0U);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    EXPECT_EQ(g >> ((sizeof(g) - 1) * 8), 0U) << seed;
#else
    EXPECT_EQ(g & 0xFFU, 0U) << seed;
#endif
  }
  EXPECT_NE(rt::stack_guard_from_entropy(1), rt::stack_guard_from_entropy(2));
  static_assert(rt::stack_guard_from_entropy(42) == rt::stack_guard_from_entropy(42));
}

} // namespace
