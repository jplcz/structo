// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include <structo/debug/crash_dump.hpp>

#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/span.hpp>

#include <cstdint>
#include <string>

using namespace structo::debug;
using u8 = std::uint8_t;
using u64 = std::uint64_t;

namespace {

using region = reloco::array<u8, 4096>;

std::string text(reloco::span<const u8> bytes) {
  std::string s;
  for (const u8 c : bytes)
    s += static_cast<char>(c);
  return s;
}
std::string text(reloco::string_view v) {
  std::string s;
  for (const char c : v)
    s += c;
  return s;
}

/** A stack of 64-bit words from `base`. */
struct stack {
  static constexpr u64 base = 0x4000;
  reloco::array<u8, 256> bytes{};
  void word(u64 at, u64 v) noexcept { detail::crash_put(bytes.as_span().subspan(at - base, 8), v); }
};

std::string calls(const crash_dump &d) {
  std::string s;
  d.each_cpu([&](const crash_dump::cpu &c) noexcept {
    d.backtrace(c, [&s](u64 at) noexcept { s += std::to_string(at) + " "; });
  });
  return s;
}

} // namespace

TEST(CrashDump, WritesAndFinds) {
  region r{};
  EXPECT_FALSE(crash_dump::find(r.as_span()).has_value());
  arm64_frame f;
  f.x[3] = 0x1234567890ABCDEF;
  f.sp = 0x4000;
  f.pc = 0x1000;
  f.pstate = 5;
  const reloco::array<u8, 5> memory{1, 2, 3, 4, 5};
  crash_writer w(r.as_span());
  EXPECT_TRUE(w.reason("it broke"));
  EXPECT_TRUE(w.cpu<gdb_arm64>(2, f));
  EXPECT_TRUE(w.memory(0x4000, memory.as_span()));
  EXPECT_TRUE(w.log(100, [](auto &&put) noexcept {
    put("one\n");
    put("two\n");
  }));
  EXPECT_TRUE(w.build(memory.as_span()));
  EXPECT_TRUE(w.finish());

  const auto d = crash_dump::find(r.as_span());
  ASSERT_TRUE(d.has_value());
  EXPECT_TRUE(d->complete());
  EXPECT_EQ(d->bytes().size(), w.size());
  EXPECT_EQ(text(d->first(crash_note::reason)), "it broke");
  EXPECT_EQ(text(d->first(crash_note::log)), "one\ntwo\n");
  EXPECT_EQ(d->first(crash_note::build).size(), 5u);
  int cpus = 0;
  d->each_cpu([&cpus](const crash_dump::cpu &c) noexcept {
    ++cpus;
    EXPECT_EQ(c.number, 2u);
    EXPECT_EQ(c.arch, crash_arch::arm64);
    EXPECT_EQ(c.get(3), 0x1234567890ABCDEFu);
    EXPECT_EQ(c.pc(), 0x1000u);
    EXPECT_EQ(c.sp(), 0x4000u);
    EXPECT_EQ(c.get(33), 5u);
    EXPECT_EQ(c.get(34), 0u);
  });
  EXPECT_EQ(cpus, 1);
  reloco::array<u8, 2> two{};
  EXPECT_TRUE(d->read_memory(0x4003, two.as_span()));
  EXPECT_EQ(two[1], 5);
  EXPECT_FALSE(d->read_memory(0x4004, two.as_span()));
  EXPECT_FALSE(d->read_memory(0x3FFF, two.as_span()));

  clear_crash_dump(r.as_span());
  EXPECT_FALSE(crash_dump::find(r.as_span()).has_value());
}

TEST(CrashDump, WhatWasWrittenBeforeADamageIsKept) {
  region r{};
  crash_writer w(r.as_span());
  ASSERT_TRUE(w.reason("one"));
  const std::size_t one = w.size();
  ASSERT_TRUE(w.reason("two"));
  const std::size_t two = w.size();
  { // not finished
    const auto d = crash_dump::find(r.as_span());
    ASSERT_TRUE(d.has_value());
    EXPECT_FALSE(d->complete());
    EXPECT_EQ(d->bytes().size(), two);
  }
  ASSERT_TRUE(w.finish());
  // Whichever byte of the second note is damaged, the first is there and the rest is not.
  for (std::size_t i = one; i < two - 1; ++i) { // the last is padding
    r[i] = static_cast<u8>(r[i] ^ 0x10);
    const auto d = crash_dump::find(r.as_span());
    ASSERT_TRUE(d.has_value());
    EXPECT_FALSE(d->complete());
    EXPECT_EQ(d->bytes().size(), one) << i;
    r[i] = static_cast<u8>(r[i] ^ 0x10);
  }
  EXPECT_TRUE(crash_dump::find(r.as_span())->complete());
}

TEST(CrashDump, AnyRegionSize) {
  arm64_frame f;
  for (std::size_t size = 0; size < 700; ++size) {
    region r{};
    for (u8 &b : r)
      b = 0xEE;
    const auto room = r.as_span().first(size);
    crash_writer w(room);
    (void)w.reason("why");
    (void)w.cpu<gdb_arm64>(0, f);
    (void)w.memory(0x1000, 64, [](u64, reloco::span<u8>) noexcept { return true; });
    (void)w.log(50, [](auto &&put) noexcept { put("some text"); });
    (void)w.finish();
    EXPECT_LE(w.size(), size);
    EXPECT_EQ(r[size], 0xEE); // nothing beyond
    if (const auto d = crash_dump::find(room)) {
      EXPECT_EQ(text(d->first(crash_note::reason)), std::string("why").substr(0, d->first(crash_note::reason).size()));
    }
  }
}

TEST(CrashDump, MemoryEndsWhereItCannotBeRead) {
  region r{};
  crash_writer w(r.as_span());
  const auto read = [](u64 at, reloco::span<u8> out) noexcept {
    if (reloco::saturating_sum(at, out.size()) > 0x1000 + 777)
      return false;
    for (u8 &b : out)
      b = static_cast<u8>(at++);
    return true;
  };
  EXPECT_FALSE(w.memory(0x1000, 2000, read));
  EXPECT_FALSE(w.memory(0x9000, 16, read)); // no note at all
  const auto d = crash_dump::find(r.as_span());
  ASSERT_TRUE(d.has_value());
  int notes = 0;
  d->each([&notes](const crash_dump::note &n) noexcept {
    ++notes;
    ASSERT_EQ(n.data.size(), 8u + 777);
    EXPECT_EQ(n.data[8 + 776], static_cast<u8>(776));
  });
  EXPECT_EQ(notes, 1);
}

TEST(CrashDump, StacksAreWholeBlocks) {
  for (const u64 lowest : {u64{0x1000}, u64{0x2000}}) { // the second has nothing before the stack pointer's block
    region r{};
    crash_writer w(r.as_span());
    EXPECT_TRUE(w.stack(0x2010, 100, [lowest](u64 at, reloco::span<u8>) noexcept { return at >= lowest; }));
    const auto d = crash_dump::find(r.as_span());
    ASSERT_TRUE(d.has_value());
    d->each([lowest](const crash_dump::note &n) noexcept {
      const u64 from = lowest == 0x1000 ? 0x1F80 : 0x2000;
      EXPECT_EQ(detail::crash_get(n.data.first(8)), from);
      EXPECT_EQ(n.data.size() - 8, 0x2080 - from);
    });
  }
}

TEST(CrashDump, LogKeepsItsEnd) {
  for (std::size_t limit = 0; limit < 60; ++limit) {
    region r{};
    crash_writer w(r.as_span());
    std::string all;
    for (int i = 0; i < 12; ++i)
      all += std::to_string(i) + ",";
    EXPECT_EQ(w.log(limit,
                    [&all](auto &&put) noexcept {
                      for (const char c : all)
                        put(reloco::string_view(&c, 1));
                    }),
              limit >= all.size() || all.empty());
    const auto d = crash_dump::find(r.as_span());
    ASSERT_EQ(d.has_value(), limit != 0);
    if (d) {
      EXPECT_EQ(text(d->first(crash_note::log)), all.size() <= limit ? all : all.substr(all.size() - limit)) << limit;
    }
  }
}

TEST(CrashDump, BacktraceByFramePointers) {
  stack s;
  s.word(0x4020, 0x4060); // frame of the function: caller's frame, return address
  s.word(0x4028, 200);
  s.word(0x4060, 0);
  s.word(0x4068, 300);
  arm64_frame f;
  f.pc = 100;
  f.sp = 0x4000;
  f.x[29] = 0x4020;
  f.x[30] = 200;
  region r{};
  {
    crash_writer w(r.as_span());
    ASSERT_TRUE(w.cpu<gdb_arm64>(0, f));
    ASSERT_TRUE(w.memory(stack::base, s.bytes.as_span()));
  }
  EXPECT_EQ(calls(*crash_dump::find(r.as_span())), "100 199 299 ");
  f.x[30] = 150; // a function without a frame of its own
  {
    crash_writer w(r.as_span());
    ASSERT_TRUE(w.cpu<gdb_arm64>(0, f));
    ASSERT_TRUE(w.memory(stack::base, s.bytes.as_span()));
  }
  EXPECT_EQ(calls(*crash_dump::find(r.as_span())), "100 149 199 299 ");
  // Frames that go round in a circle, and no stack at all.
  s.word(0x4060, 0x4020);
  x86_64_frame x;
  x.rip = 7;
  x.r[6] = 0x4020;
  {
    crash_writer w(r.as_span());
    ASSERT_TRUE(w.cpu<gdb_x86_64>(0, x));
    ASSERT_TRUE(w.memory(stack::base, s.bytes.as_span()));
    x.r[6] = 0x9000;
    ASSERT_TRUE(w.cpu<gdb_x86_64>(1, x));
  }
  EXPECT_EQ(calls(*crash_dump::find(r.as_span())), "7 199 299 7 ");
}

TEST(CrashDump, ArmBacktrace) {
  region r{};
  auto calls_of = [&r](const arm_frame &f, const stack &s) {
    crash_writer w(r.as_span());
    EXPECT_TRUE(w.cpu<gdb_arm>(0, f));
    EXPECT_TRUE(w.memory(stack::base, s.bytes.as_span()));
    return calls(*crash_dump::find(r.as_span()));
  };
  arm_frame f;
  f.pc = 1000;
  f.lr = 1001; // of a call that has returned
  f.r[11] = 0x4024;
  { // GCC: the frame pointer is on the return address, with the caller's below it
    stack s;
    s.word(0x4020, 0x4064 | (u64{200} << 32));
    s.word(0x4060, 300ull << 32);
    f.lr = 200;
    EXPECT_EQ(calls_of(f, s), "1000 199 299 ");
  }
  { // GCC, in a function that calls nobody: only the caller's frame pointer, and then the caller's frame
    stack s;
    s.word(0x4020, 0x4064ull << 32);
    s.word(0x4028, 0x4090);
    s.word(0x4060, 0x4094 | (u64{300} << 32));
    s.word(0x4090, 400ull << 32);
    EXPECT_EQ(calls_of(f, s), "1000 199 299 399 ");
  }
  { // Clang: on the caller's frame pointer
    stack s;
    s.word(0x4020, 0x4060ull << 32);
    s.word(0x4028, 201);
    s.word(0x4060, u64{301} << 32);
    f.lr = 201;
    EXPECT_EQ(calls_of(f, s), "1000 199 299 ");
    f.cpsr = gdb_arm::thumb; // r7 is the frame pointer
    f.r[7] = 0x4060;
    f.lr = 301;
    EXPECT_EQ(calls_of(f, s), "1000 299 ");
  }
}

TEST(CrashDump, Report) {
  region r{};
  riscv_frame<std::uint32_t> f;
  f.pc = 0x80001234;
  f.x[2] = 0x80004000;
  {
    crash_writer w(r.as_span());
    ASSERT_TRUE(w.reason("no reason"));
    ASSERT_TRUE(w.cpu<gdb_riscv<std::uint32_t>>(3, f));
    ASSERT_TRUE(w.log(100, [](auto &&put) noexcept { put("last words\n"); }));
  }
  std::string out;
  print_crash_dump(
      *crash_dump::find(r.as_span()), [&out](reloco::string_view s) noexcept { out += text(s); },
      [](u64 at, auto &&print) noexcept {
        if (at == 0x80001234)
          print("main");
      });
  EXPECT_EQ(out, "crash: no reason\n"
                 "CPU 3:\n"
                 "    zero 00000000      ra 00000000      sp 80004000      gp 00000000\n"
                 "      tp 00000000      t0 00000000      t1 00000000      t2 00000000\n"
                 "      s0 00000000      s1 00000000      a0 00000000      a1 00000000\n"
                 "      a2 00000000      a3 00000000      a4 00000000      a5 00000000\n"
                 "      a6 00000000      a7 00000000      s2 00000000      s3 00000000\n"
                 "      s4 00000000      s5 00000000      s6 00000000      s7 00000000\n"
                 "      s8 00000000      s9 00000000     s10 00000000     s11 00000000\n"
                 "      t3 00000000      t4 00000000      t5 00000000      t6 00000000\n"
                 "      pc 80001234\n"
                 "  calls:\n"
                 "    80001234 main\n"
                 "log:\n"
                 "last words\n"
                 "(the dump is not complete)\n");
}
