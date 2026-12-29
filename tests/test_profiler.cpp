// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "scoped_threads.hpp"
#include "test_cell.hpp"

#include <gtest/gtest.h>

#include <structo/debug/coverage.hpp>
#include <structo/debug/profiler.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

using namespace structo::debug;
using u8 = std::uint8_t;
using u64 = std::uint64_t;

namespace {

/** Words on a stack. */
struct RELOCO_OWNER memory {
  std::map<u64, u64> words{};
  bool operator()(u64 at, reloco::span<u8> out) const noexcept {
    if (words.count(at) == 0) {
      return false;
    }
    u64 v = words.at(at);
    for (u8 &b : out) {
      b = static_cast<u8>(v & 0xFF);
      v >>= 8;
    }
    return true;
  }
};

template <typename Profiler> std::string folded(const Profiler &p) {
  std::string s;
  write_folded(p, [&s](reloco::string_view v) noexcept {
    for (const char c : v) {
      s += c;
    }
  });
  return s;
}

using x86 = profiler<gdb_x86_64, 4>;
struct bench {
  test_cell<reloco::array<x86::cpu, 2>> cpus{};
  test_cell<reloco::array<x86::stack, 8>> stacks{};
  test_cell<x86> prof{*cpus, *stacks};
  bench() = default;
  bench(const bench &) = delete;
  bench &operator=(const bench &) = delete;
};

x86_64_frame at(u64 pc, u64 frame) {
  x86_64_frame f;
  f.rip = pc;
  f.r[6] = frame;
  return f;
}

} // namespace

TEST(Profiler, CountsStacks) {
  const bench b;
  memory m;
  m.words = {{0x1000, 0x1100}, {0x1008, 0x501}, {0x1100, 0x1200}, {0x1108, 0x601}, {0x1200, 0}, {0x1208, 0}};
  b.prof->sample(0, at(0x400, 0x1000), m); // not started
  EXPECT_EQ(b.prof->samples(), 0U);
  b.prof->start();
  for (int i = 0; i < 12; ++i) {
    b.prof->sample(0, at(0x400, 0x1000), m);
  }
  b.prof->sample(0, at(0x404, 0x1000), m);
  b.prof->sample(1, at(0x400, 0x1000), m);
  b.prof->sample(1, at(0xABCDEF0123, 7), m); // no frame there
  b.prof->sample(2, at(0x400, 0x1000), m);   // no such CPU
  b.prof->stop();
  b.prof->sample(0, at(0x400, 0x1000), m);
  EXPECT_EQ(b.prof->samples(), 15U);
  EXPECT_EQ(b.prof->dropped(), 0U);
  const std::string s = folded(*b.prof);
  EXPECT_NE(s.find("0x600;0x500;0x400 12\n"), std::string::npos) << s;
  EXPECT_NE(s.find("0x600;0x500;0x404 1\n"), std::string::npos) << s;
  EXPECT_NE(s.find("0x600;0x500;0x400 1\n"), std::string::npos) << s;
  EXPECT_NE(s.find("0xabcdef0123 1\n"), std::string::npos) << s;

  std::string named;
  write_folded(
      *b.prof, [&named](reloco::string_view v) noexcept { named += v.empty() ? ' ' : v[0]; },
      [](u64 pc, auto &&print) noexcept { print(pc == 0x600 ? "main" : "?"); });
  EXPECT_NE(named.find("m;?;?"), std::string::npos) << named;

  b.prof->clear();
  EXPECT_EQ(folded(*b.prof), "");
  EXPECT_EQ(b.prof->samples(), 0U);
}

TEST(Profiler, DeepStacksAndFullTables) {
  const bench b;
  memory m;
  for (u64 i = 0; i < 20; ++i) {
    m.words[0x1000 + i * 0x10] = 0x1000 + (i + 1) * 0x10;
    m.words[0x1008 + i * 0x10] = 0x501 + i;
  }
  b.prof->start();
  b.prof->sample(0, at(0x400, 0x1000), m);
  EXPECT_EQ(folded(*b.prof), "0x502;0x501;0x500;0x400 1\n"); // the innermost four
  for (u64 i = 0; i < 10; ++i) {
    b.prof->sample(0, at(0x800 + i, 0), m); // four stacks fit for each CPU
  }
  b.prof->sample(0, at(0x400, 0x1000), m);
  EXPECT_EQ(b.prof->samples(), 12U);
  EXPECT_EQ(b.prof->dropped(), 7U);
  EXPECT_NE(folded(*b.prof).find("0x502;0x501;0x500;0x400 2\n"), std::string::npos);

  // A sample that interrupts another one, as an NMI would.
  b.prof->sample(1, at(0x400, 0x1000), [&](u64 a, reloco::span<u8> out) noexcept {
    b.prof->sample(1, at(0x900, 0), m);
    return m(a, out);
  });
  EXPECT_GE(b.prof->dropped(), 8U);
  EXPECT_NE(folded(*b.prof).find("0x502;0x501;0x500;0x400 1\n"), std::string::npos);

  const x86 none{{}, {}};
  none.start();
  none.sample(0, at(1, 1), m);
  EXPECT_EQ(folded(none), "");
}

TEST(Profiler, OtherArchitectures) {
  const auto run = [](auto arch, auto frame, const memory &m) {
    using type = profiler<decltype(arch), 8>;
    const test_cell<reloco::array<typename type::cpu, 1>> cpus;
    const test_cell<reloco::array<typename type::stack, 4>> stacks;
    const test_cell<type> p(*cpus, *stacks);
    p->start();
    p->sample(0, frame, m);
    return folded(*p);
  };
  memory m;
  arm64_frame a;
  a.pc = 0x4000;
  a.x[29] = 0x100;
  a.x[30] = 0x5004;
  m.words = {{0x100, 0x200}, {0x108, 0x5004}, {0x200, 0}, {0x208, 0x6004}};
  EXPECT_EQ(run(gdb_arm64{}, a, m), "0x6003;0x5003;0x4000 1\n");

  riscv_frame<std::uint64_t> r;
  r.pc = 0x4000;
  r.x[8] = 0x110;
  r.x[1] = 0x5004;
  m.words = {{0x100, 0x210}, {0x108, 0x5004}, {0x200, 0}, {0x208, 0x6004}};
  EXPECT_EQ(run(gdb_riscv<std::uint64_t>{}, r, m), "0x6003;0x5003;0x4000 1\n");

  riscv_frame<std::uint32_t> r32;
  r32.pc = 0x4000;
  r32.x[8] = 0x108;
  r32.x[1] = 0x5004;
  m.words = {{0x100, 0x208}, {0x104, 0x5004}, {0x200, 0}, {0x204, 0x6004}};
  EXPECT_EQ(run(gdb_riscv<std::uint32_t>{}, r32, m), "0x6003;0x5003;0x4000 1\n");

  i386_frame i;
  i.eip = 0x4000;
  i.r[5] = 0x100;
  m.words = {{0x100, 0x200}, {0x104, 0x5004}, {0x200, 0}, {0x204, 0x6004}};
  EXPECT_EQ(run(gdb_i386{}, i, m), "0x6003;0x5003;0x4000 1\n");

  arm_frame t; // Thumb: r7, and addresses with bit 0 set
  t.pc = 0x4000;
  t.cpsr = 0x20;
  t.r[7] = 0x100;
  t.lr = 0x5005;
  m.words = {{0x100, 0x200}, {0x104, 0x5005}, {0x200, 0}, {0x204, 0x6005}};
  EXPECT_EQ(run(gdb_arm{}, t, m), "0x6003;0x5003;0x4000 1\n");
}

TEST(Profiler, IsReadWhileItRuns) {
  const bench b;
  b.prof->start();
  const x86 &prof = *b.prof;
  with_threads([&](scoped_threads &cpus) {
    for (std::size_t n = 0; n < 2; ++n) {
      cpus.spawn([&prof, n]() noexcept {
        const memory none;
        for (u64 i = 0; i < 20'000; ++i) {
          prof.sample(n, at(0x400 + i % 4, 0), none);
        }
      });
    }
    for (int i = 0; i < 100; ++i) {
      prof.each([](reloco::span<const u64> calls, std::uint32_t count) noexcept {
        EXPECT_EQ(calls.size(), 1U);
        EXPECT_GE(calls[0], 0x400U);
        EXPECT_GE(count, 1U);
      });
    }
  });
  u64 all = 0;
  b.prof->each([&all](reloco::span<const u64>, std::uint32_t count) noexcept { all += count; });
  EXPECT_EQ(all, 40'000U);
  EXPECT_EQ(b.prof->dropped(), 0U);
}

TEST(Coverage, RawProfile) {
  alignas(8) reloco::array<std::byte, 128> data{};
  alignas(8) reloco::array<std::byte, 24> counters{};
  reloco::array<std::byte, 3> bitmap{std::byte{1}, std::byte{2}, std::byte{3}};
  const reloco::array<std::byte, 5> names{std::byte{'n'}};
  const auto word = [](const std::vector<std::byte> &v, std::size_t n) {
    u64 w = 0;
    for (std::size_t i = 8; i-- != 0;) {
      w = w << 8 | std::to_integer<u64>(v.at(8 * n + i));
    }
    return w;
  };
  counters[8] = std::byte{7};
  auto write = [&](std::uint32_t version, std::size_t size) {
    coverage_sections s;
    s.version = version;
    s.data = reloco::span<const std::byte>(data).first(size);
    s.counters = counters;
    s.bitmap = bitmap;
    s.names = names;
    std::vector<std::byte> out;
    const auto ok = write_coverage(s, [&out](reloco::span<const std::byte> p) noexcept -> reloco::result<void> {
      for (const std::byte b : p) {
        out.push_back(b);
      }
      return {};
    });
    EXPECT_TRUE(ok.has_value());
    return out;
  };
  if constexpr (sizeof(void *) == 8) {
    const auto v = write(10, 128);
    ASSERT_EQ(v.size(), 16U * 8 + 128 + 24 + 8 + 8);
    EXPECT_EQ(word(v, 0), 0xFF6C70726F667281U);
    EXPECT_EQ(word(v, 1), 10U);
    EXPECT_EQ(word(v, 3), 2U); // functions
    EXPECT_EQ(word(v, 5), 3U); // counters
    EXPECT_EQ(word(v, 7), 3U); // bytes of the bitmap, and what fills them up
    EXPECT_EQ(word(v, 8), 5U);
    EXPECT_EQ(word(v, 9), 5U); // bytes of names
    EXPECT_EQ(word(v, 15), 2U);
    EXPECT_EQ(word(v, 16 + 16 + 1), 7U); // the counter
    EXPECT_EQ(write(8, 96).size(), 11U * 8 + 96 + 24 + 8 + 8);
    EXPECT_EQ(write(9, 128).size(), 14U * 8 + 128 + 24 + 8 + 8);
    EXPECT_EQ(write(11, 72).size(), 19U * 8 + 72 + 24 + 8 + 8);
  }

  coverage_sections s;
  const auto nowhere = [](reloco::span<const std::byte>) noexcept -> reloco::result<void> {
    return reloco::unexpected(reloco::error::io_error);
  };
  const auto error_of = [&nowhere](const coverage_sections &from) {
    const auto r = write_coverage(from, nowhere);
    return r ? reloco::error{} : r.error();
  };
  EXPECT_EQ(error_of(s), reloco::error::not_found);
  s.data = data;
  s.counters = counters;
  s.bitmap = bitmap;
  s.version = 12;
  EXPECT_EQ(error_of(s), reloco::error::unsupported_operation);
  s.version = 10;
  EXPECT_EQ(error_of(s), reloco::error::io_error);
  s.data = reloco::span<const std::byte>(data).first(100);
  EXPECT_EQ(error_of(s), reloco::error::unsupported_operation);
  reset_coverage(s);
  EXPECT_EQ(counters[8], std::byte{0});
  EXPECT_EQ(bitmap[2], std::byte{0});
#if defined(__ELF__)
  EXPECT_TRUE(coverage_sections::of_image().data.empty()); // this program was not compiled for it
#endif
}
