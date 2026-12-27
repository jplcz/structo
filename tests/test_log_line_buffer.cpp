// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <reloco/lifetime.hpp>
#include <structo/log_line_buffer.hpp>

#include <gtest/gtest.h>

#include <utility>

#include <atomic>
#include <reloco/array.hpp>
#include <reloco/guarded_mutex.hpp>
#include <reloco/inline_string.hpp>

namespace {

using namespace structo;
using microfmt::log::extended_log_msg;
using microfmt::log::level;

using text_t = reloco::inline_string<32>;

struct rec {
  text_t text;
  level lvl{level::info};
  text_t name;
  std::uint32_t pid{0};
};

// Fixed-capacity record log: the suite avoids std containers.
struct records {
  reloco::array<rec, 8> items{};
  std::size_t count{0};

  bool empty() const noexcept { return count == 0; }
  std::size_t size() const noexcept { return count; }
  const rec &operator[](std::size_t i) const noexcept RELOCO_LIFETIMEBOUND { return items[i]; }
};

// An extended sink is shared by every writer (Sync): the records sit behind a lock, the flush count is an atomic.
struct collector {
  reloco::guarded_mutex<records> log;
  mutable std::atomic<int> flush_count{0};

  // What was logged so far, copied out under the lock.
  records recs() const noexcept { return *log.lock(); }
  int flushes() const noexcept { return flush_count.load(); }
};

struct collector_tag {};

} // namespace

template <> struct microfmt::log::extended_log_sink_traits<collector_tag> {
  using context_type = collector;
  static void log(const collector &c, const extended_log_msg &m) noexcept {
    auto recs = c.log.lock();
    if (recs->count == recs->items.size()) {
      return;
    }
    rec &r = recs->items[recs->count++];
    EXPECT_TRUE(r.text.try_assign(m.payload).has_value());
    EXPECT_TRUE(r.name.try_assign(m.logger_name).has_value());
    r.lvl = m.lvl;
    r.pid = m.meta.pid;
  }
  static void flush(const collector &c) noexcept { c.flush_count.fetch_add(1); }
};

namespace {

struct LogLineBuffer : ::testing::Test {
  collector col;
  log_line_buffer<8> lb{microfmt::log::extended_log_sink(collector_tag{}, col)};
};

TEST_F(LogLineBuffer, SlicesLinesWithoutNewline) {
  lb.write("one\ntwo\n");
  ASSERT_EQ(col.recs().size(), 2U);
  EXPECT_EQ(col.recs()[0].text.view(), "one");
  EXPECT_EQ(col.recs()[1].text.view(), "two");
}

TEST_F(LogLineBuffer, JoinsPiecesAndKeepsPartialUntilFlush) {
  lb.write("ab");
  lb.write("cd");
  EXPECT_TRUE(col.recs().empty());
  EXPECT_EQ(lb.pending(), 4U);
  lb.flush();
  ASSERT_EQ(col.recs().size(), 1U);
  EXPECT_EQ(col.recs()[0].text.view(), "abcd");
  EXPECT_EQ(col.flushes(), 1);
  lb.flush(); // nothing pending: no empty record
  EXPECT_EQ(col.recs().size(), 1U);
}

TEST_F(LogLineBuffer, EmptyLineIsEmptyRecord) {
  lb.write("\n");
  ASSERT_EQ(col.recs().size(), 1U);
  EXPECT_EQ(col.recs()[0].text.view(), "");
}

TEST_F(LogLineBuffer, SplitsWhenFullButNotOnExactFit) {
  lb.write("12345678\n"); // exactly capacity, then newline: one record
  ASSERT_EQ(col.recs().size(), 1U);
  EXPECT_EQ(col.recs()[0].text.view(), "12345678");
  lb.write("123456789\n"); // one over: split
  ASSERT_EQ(col.recs().size(), 3U);
  EXPECT_EQ(col.recs()[1].text.view(), "12345678");
  EXPECT_EQ(col.recs()[2].text.view(), "9");
}

TEST_F(LogLineBuffer, FullBufferWaitsForNextCharBeforeEmitting) {
  lb.write("12345678");
  EXPECT_TRUE(col.recs().empty());
  lb.put('9');
  ASSERT_EQ(col.recs().size(), 1U);
  EXPECT_EQ(col.recs()[0].text.view(), "12345678");
}

TEST_F(LogLineBuffer, ChangingSettingsFlushesPartialWithOldOnes) {
  lb.set_logger_name("a");
  lb.set_level(level::warn);
  lb.write("part");
  lb.set_level(level::warn); // unchanged: keeps the partial line
  EXPECT_TRUE(col.recs().empty());
  lb.set_level(level::err);
  ASSERT_EQ(col.recs().size(), 1U);
  EXPECT_EQ(col.recs()[0].lvl, level::warn);
  EXPECT_EQ(col.recs()[0].name.view(), "a");
  microfmt::log::log_meta m;
  m.pid = 5;
  lb.write("x\n");
  lb.set_meta(m);
  lb.write("y\n");
  ASSERT_EQ(col.recs().size(), 3U);
  EXPECT_EQ(col.recs()[1].lvl, level::err);
  EXPECT_EQ(col.recs()[2].pid, 5U);
}

TEST_F(LogLineBuffer, PrintFormatsIntoLines) {
  lb.print("{}-{}\n", 1, 2);
  ASSERT_EQ(col.recs().size(), 1U);
  EXPECT_EQ(col.recs()[0].text.view(), "1-2");
}

struct LogLineBufferOutline : ::testing::Test {};
struct LogLineBufferRef : ::testing::Test {};

TEST_F(LogLineBufferOutline, UsesCallerCArray) {
  collector col;
  RELOCO_UNSAFE("the C array the constructor under test takes") char storage[4]{};
  outline_log_line_buffer lb(storage, microfmt::log::extended_log_sink(collector_tag{}, col));
  EXPECT_EQ(lb.capacity(), 4U);
  lb.write("abcdef\n");
  ASSERT_EQ(col.recs().size(), 2U);
  EXPECT_EQ(col.recs()[0].text.view(), "abcd");
  EXPECT_EQ(col.recs()[1].text.view(), "ef");
}

TEST_F(LogLineBufferRef, ErasesInlineAndOutline) {
  collector col;
  const microfmt::log::extended_log_sink up(collector_tag{}, col);
  log_line_buffer<16> inl(up);
  RELOCO_UNSAFE("the C array the constructor under test takes") char storage[16]{};
  outline_log_line_buffer out(storage, up);

  log_line_buffer_ref ref;
  EXPECT_FALSE(ref);
  ref = log_line_buffer_ref(inl);
  ref.write("inline\n");
  ref = log_line_buffer_ref(out);
  ref.print("{}\n", "outline");
  ASSERT_EQ(col.recs().size(), 2U);
  EXPECT_EQ(col.recs()[0].text.view(), "inline");
  EXPECT_EQ(col.recs()[1].text.view(), "outline");
}

TEST_F(LogLineBufferRef, EmptyReferenceIsHarmless) {
  log_line_buffer_ref ref;
  EXPECT_FALSE(ref);
  ref.set_level(level::err);
  ref.set_logger_name("x");
  ref.set_meta({});
  ref.write("text\n");
  ref.put('c');
  ref.print("{}\n", 1);
  ref.as_sink().write("ignored");
  ref.flush();
  EXPECT_EQ(ref.pending(), 0U);
  EXPECT_EQ(ref.capacity(), 0U);
  EXPECT_FALSE(ref.get().has_value());
}

template <typename T>
concept as_sink_borrowable = requires { std::declval<T>().as_sink(); };
static_assert(!as_sink_borrowable<log_line_buffer<8>> && !as_sink_borrowable<outline_log_line_buffer>);

template <typename T>
concept mutable_on_temporary = requires { std::declval<T>().write(microfmt::string_view{}); };
static_assert(!mutable_on_temporary<log_line_buffer<8>> && !mutable_on_temporary<outline_log_line_buffer>);
static_assert(std::is_same_v<decltype(&log_line_buffer_base::flush), void (log_line_buffer_base::*)() & noexcept>);

} // namespace
