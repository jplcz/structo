// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// kcsan_runtime without compiler instrumentation: the wait of the one that watches is where the test lets the other
// one run, so each race happens for certain (test_kcsan_runtime_integration.cpp has real ones).

#include "test_global.hpp"

#include <gtest/gtest.h>
#include <structo/runtime/kcsan.hpp>

#include <reloco/array.hpp>

#include <cstdint>
#include <string>
#include <vector>

#if defined(__clang__) || defined(__GNUC__)

namespace {

namespace rt = structo::rt;

struct access {
  std::uintptr_t address;
  std::size_t size;
  unsigned kind;
  std::uintptr_t where;
};
struct state {
  reloco::array<rt::kcsan_context, 2> contexts{};
  std::size_t current = 0;
  std::vector<access> others{}; // what the other does during the next wait
  std::vector<rt::kcsan_report> reports{};
  reloco::array<std::uint64_t, 4096> memory{}; // 8 pages
  std::size_t change = ~std::size_t{0};        // this word changes in the next wait, without a word
  bool enabled = true;
};
const test_global<state> shared;

template <int Id> struct traits {
  static rt::kcsan_context &context() noexcept {
    RELOCO_UNSAFE("only this thread uses the state") { return shared.get().contexts[shared.get().current]; }
  }
  static void delay() noexcept;
  static void report(const rt::kcsan_report &r) noexcept {
    RELOCO_UNSAFE("only this thread uses the state") { shared.get().reports.push_back(r); }
  }
  static bool enabled() noexcept {
    RELOCO_UNSAFE("only this thread uses the state") { return shared.get().enabled; }
  }
  static std::uint64_t current() noexcept {
    RELOCO_UNSAFE("only this thread uses the state") { return shared.get().current; }
  }
  static constexpr std::uint32_t watch_every = Id == 2 ? 100 : 1;
  static constexpr bool multi_shot = Id != 1;
};
template <int Id = 0> using runtime = rt::kcsan_runtime<traits<Id>>;

template <int Id> void traits<Id>::delay() noexcept {
  RELOCO_UNSAFE("only this thread uses the state") {
    state &s = shared.get();
    const std::vector<access> others = std::move(s.others);
    s.others.clear();
    if (s.change < s.memory.size())
      ++s.memory[s.change];
    s.change = ~std::size_t{0};
    const std::size_t me = s.current;
    s.current = 1 - me;
    for (const access &a : others)
      runtime<Id>::check(a.address, a.size, a.kind, a.where);
    s.current = me;
  }
}

constexpr unsigned W = runtime<>::write, R = runtime<>::read, A = runtime<>::atomic, X = runtime<>::assertion;

class Kcsan : public ::testing::Test {
protected:
  void SetUp() override {
    RELOCO_UNSAFE("only this thread uses the state") { shared.get() = state{}; }
  }
  static std::uintptr_t at(std::size_t offset) {
    RELOCO_UNSAFE("only this thread uses the state, and the offset is in it") {
      const auto start = reinterpret_cast<std::uintptr_t>(shared.get().memory.data());
      return ((start + 4095) & ~std::uintptr_t{4095}) + offset;
    }
  }
  static void other(std::uintptr_t address, std::size_t size, unsigned kind, std::uintptr_t where = 0x200) {
    RELOCO_UNSAFE("only this thread uses the state") { shared.get().others.push_back({address, size, kind, where}); }
  }
  template <int Id = 0>
  static void watch(std::uintptr_t address, std::size_t size, unsigned kind, std::uintptr_t where = 0x100) {
    RELOCO_UNSAFE("only this thread uses the state") { shared.get().contexts[0].skip = 0; }
    RELOCO_UNSAFE("the tests use the state's memory") { runtime<Id>::check(address, size, kind, where); }
  }
  static std::vector<rt::kcsan_report> reports() {
    RELOCO_UNSAFE("only this thread uses the state") {
      std::vector<rt::kcsan_report> r = shared.get().reports;
      shared.get().reports.clear();
      return r;
    }
  }
};

} // namespace

TEST_F(Kcsan, WhatIsARace) {
  struct item {
    unsigned first, second;
    bool race;
  };
  const std::vector<item> cases{
      {R, R, false},         {R, W, true},         {W, R, true},         {W, W, true},         {R | W, R, true},
      {R, R | A, false},     {R, W | A, true},     {W, R | A, true},     {W, R | W | A, true}, {R | X, R, false},
      {R | X, R | A, false}, {R | X, W | A, true}, {W | X, R | A, true}, {W | X, R, true},
  };
  for (const auto &c : cases) {
    other(at(64), 4, c.second);
    watch(at(64), 4, c.first);
    EXPECT_EQ(reports().size(), c.race ? 1u : 0u) << c.first << " " << c.second;
  }
}

TEST_F(Kcsan, OnlyTheSameBytes) {
  struct item {
    std::size_t first, first_size, second, second_size;
    bool race;
  };
  const std::vector<item> cases{
      {64, 4, 68, 4, false},     {64, 4, 60, 4, false},     {64, 8, 71, 1, true},         {71, 1, 64, 8, true},
      {64, 4, 72, 4, false},     {4094, 4, 4097, 1, true},  {4096, 4, 4090, 8, true},     {4096, 4, 4090, 6, false},
      {4090, 6, 4096, 4, false}, {5000, 1, 0, 20000, true}, {64, 4, 64 + 4096, 4, false},
  };
  for (const auto &c : cases) {
    other(at(c.second), c.second_size, W);
    watch(at(c.first), c.first_size, W);
    EXPECT_EQ(reports().size(), c.race ? 1u : 0u) << c.first << " " << c.second;
  }
}

TEST_F(Kcsan, ReportsBothSides) {
  RELOCO_UNSAFE("only this thread uses the state") { shared.get().change = 512 + 1; }
  RELOCO_UNSAFE("only this thread uses the state") {
    const auto word = reinterpret_cast<std::uintptr_t>(shared.get().memory.data()) + (512 + 1) * 8;
    other(word, 8, W);
    watch(word, 8, R);
    const auto r = reports();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_TRUE(r.at(0).has_other);
    EXPECT_TRUE(r.at(0).has_values);
    EXPECT_EQ(r.at(0).old_value + 1, r.at(0).new_value);
    char expected[400];
    std::snprintf(expected, sizeof expected,
                  "BUG: KCSAN: data-race at pc 0x100 / pc 0x200\n"
                  "write to 0x%llx of 8 bytes by 1 at pc 0x200\n"
                  "read to 0x%llx of 8 bytes by 0 at pc 0x100\n"
                  "value changed: 0x0000000000000000 -> 0x0000000000000001",
                  static_cast<unsigned long long>(word), static_cast<unsigned long long>(word));
    std::string text;
    microfmt::format_to(microfmt::sink{&text,
                                       [](void *to, microfmt::string_view s) noexcept {
                                         static_cast<std::string *>(to)->append(s.data(), s.size());
                                       }},
                        "{}", r.at(0));
    EXPECT_EQ(text, expected);
  }
}

TEST_F(Kcsan, ChangesOfUnknownOrigin) {
  RELOCO_UNSAFE("only this thread uses the state") {
    shared.get().change = 3;
    watch(reinterpret_cast<std::uintptr_t>(shared.get().memory.data()) + 24, 4, R);
  }
  const auto r = reports();
  ASSERT_EQ(r.size(), 1u);
  EXPECT_FALSE(r.at(0).has_other);
  EXPECT_NE(r.at(0).old_value, r.at(0).new_value);
}

TEST_F(Kcsan, EachRaceOnce) {
  for (int i = 0; i < 3; ++i) {
    other(at(64), 4, W);
    watch<1>(at(64), 4, R);
  }
  EXPECT_EQ(reports().size(), 1u);
  other(at(64), 4, W, 0x300);
  watch<1>(at(64), 4, R);
  EXPECT_EQ(reports().size(), 1u);
  EXPECT_EQ(runtime<1>::count(), 2u);
}

TEST_F(Kcsan, IgnoresWhatItIsToldTo) {
  {
    const rt::kcsan_ignore<traits<0>> quiet;
    other(at(64), 4, W);
    watch(at(64), 4, R);
    EXPECT_TRUE(reports().empty());
    RELOCO_UNSAFE("only this thread uses the state") { EXPECT_EQ(shared.get().others.size(), 1u); } // no wait
  }
  RELOCO_UNSAFE("only this thread uses the state") {
    shared.get().enabled = false;
    watch(at(64), 4, R);
    EXPECT_EQ(shared.get().others.size(), 1u);
    shared.get().enabled = true;
    watch(at(64), 4, R);
    EXPECT_EQ(reports().size(), 1u);
  }
}

TEST_F(Kcsan, ASecondOneFindsThePlaceInUse) {
  // Both others race with the first; the second of them comes too late and may watch for itself elsewhere.
  other(at(64), 4, W, 0x200);
  other(at(64), 4, W, 0x300);
  watch(at(64), 4, W);
  const auto r = reports();
  ASSERT_EQ(r.size(), 1u);
  EXPECT_EQ(r.at(0).other.return_address, 0x200u);
  other(at(64), 4, W);
  watch(at(64), 4, W); // and it is free again
  EXPECT_EQ(reports().size(), 1u);
}

TEST_F(Kcsan, Assertions) {
  static const int object = 7;
  RELOCO_UNSAFE("the object is there for the whole run") {
    const auto where = reinterpret_cast<std::uintptr_t>(&object);
    other(where, 4, R | A);
    runtime<>::assert_exclusive_writer(object);
    EXPECT_TRUE(reports().empty());
    other(where, 4, R | A);
    runtime<>::assert_exclusive_access(object);
    const auto r = reports();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_TRUE(r.at(0).watched.is_assert);
    EXPECT_NE(r.at(0).watched.return_address, 0u);
  }
}

TEST_F(Kcsan, WatchesASampleOnly) {
  unsigned waits = 0;
  for (int i = 0; i < 100'000; ++i) {
    RELOCO_UNSAFE("only this thread uses the state") {
      shared.get().change = 0;
      runtime<2>::check(at(64), 4, R, 0x100);
      waits += shared.get().change != 0 ? 1u : 0u;
    }
  }
  EXPECT_GT(waits, 800u);
  EXPECT_LT(waits, 1200u);
}

#endif
