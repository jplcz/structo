// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <structo/log_line_buffer.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using namespace structo;
using microfmt::log::extended_log_msg;
using microfmt::log::level;

struct rec {
  std::string text;
  level lvl;
  std::string name;
  std::uint32_t pid;
};

struct collector {
  std::vector<rec> recs;
  int flushes{0};
};

struct collector_tag {};

} // namespace

template <> struct microfmt::log::extended_log_sink_traits<collector_tag> {
  using context_type = collector;
  static void log(value_ref<collector> c, const extended_log_msg &m) noexcept {
    c->recs.push_back({std::string(m.payload), m.lvl, std::string(m.logger_name), m.meta.pid});
  }
  static void flush(value_ref<collector> c) noexcept { ++c->flushes; }
};

namespace {

struct fixture : ::testing::Test {
  collector col;
  log_line_buffer<8> lb{microfmt::log::extended_log_sink(collector_tag{}, col)};
};

TEST_F(fixture, SlicesLinesWithoutNewline) {
  lb.write("one\ntwo\n");
  ASSERT_EQ(col.recs.size(), 2U);
  EXPECT_EQ(col.recs[0].text, "one");
  EXPECT_EQ(col.recs[1].text, "two");
}

TEST_F(fixture, JoinsPiecesAndKeepsPartialUntilFlush) {
  lb.write("ab");
  lb.write("cd");
  EXPECT_TRUE(col.recs.empty());
  EXPECT_EQ(lb.pending(), 4U);
  lb.flush();
  ASSERT_EQ(col.recs.size(), 1U);
  EXPECT_EQ(col.recs[0].text, "abcd");
  EXPECT_EQ(col.flushes, 1);
  lb.flush(); // nothing pending: no empty record
  EXPECT_EQ(col.recs.size(), 1U);
}

TEST_F(fixture, EmptyLineIsEmptyRecord) {
  lb.write("\n");
  ASSERT_EQ(col.recs.size(), 1U);
  EXPECT_EQ(col.recs[0].text, "");
}

TEST_F(fixture, SplitsWhenFullButNotOnExactFit) {
  lb.write("12345678\n"); // exactly capacity, then newline: one record
  ASSERT_EQ(col.recs.size(), 1U);
  EXPECT_EQ(col.recs[0].text, "12345678");
  lb.write("123456789\n"); // one over: split
  ASSERT_EQ(col.recs.size(), 3U);
  EXPECT_EQ(col.recs[1].text, "12345678");
  EXPECT_EQ(col.recs[2].text, "9");
}

TEST_F(fixture, FullBufferWaitsForNextCharBeforeEmitting) {
  lb.write("12345678");
  EXPECT_TRUE(col.recs.empty());
  lb.put('9');
  ASSERT_EQ(col.recs.size(), 1U);
  EXPECT_EQ(col.recs[0].text, "12345678");
}

TEST_F(fixture, ChangingSettingsFlushesPartialWithOldOnes) {
  lb.set_logger_name("a");
  lb.set_level(level::warn);
  lb.write("part");
  lb.set_level(level::warn); // unchanged: keeps the partial line
  EXPECT_TRUE(col.recs.empty());
  lb.set_level(level::err);
  ASSERT_EQ(col.recs.size(), 1U);
  EXPECT_EQ(col.recs[0].lvl, level::warn);
  EXPECT_EQ(col.recs[0].name, "a");
  microfmt::log::log_meta m;
  m.pid = 5;
  lb.write("x\n");
  lb.set_meta(m);
  lb.write("y\n");
  ASSERT_EQ(col.recs.size(), 3U);
  EXPECT_EQ(col.recs[1].lvl, level::err);
  EXPECT_EQ(col.recs[2].pid, 5U);
}

TEST_F(fixture, PrintFormatsIntoLines) {
  lb.print("{}-{}\n", 1, 2);
  ASSERT_EQ(col.recs.size(), 1U);
  EXPECT_EQ(col.recs[0].text, "1-2");
}

} // namespace
