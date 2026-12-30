// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <reloco/lifetime.hpp>
#include <structo/log_stream_sink.hpp>

#include <reloco/cell.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/ring_buffer.hpp>
#include <reloco/spin_lock.hpp>

#include <gtest/gtest.h>

namespace {

using namespace structo;
using microfmt::log::extended_log_msg;

// "<name>: <text>\n"
struct line_format {
  std::size_t size(const extended_log_msg &m) const noexcept { return m.logger_name.size() + 2 + m.payload.size() + 1; }
  void format(const extended_log_msg &m, log_stream_writer &out) const noexcept {
    out.append(m.logger_name);
    out.append(": ");
    out.append(m.payload);
    out.put('\n');
  }
};

using sink_t = log_stream_sink<reloco::spin_lock, line_format>;

extended_log_msg make_msg(reloco::string_view text RELOCO_LIFETIMEBOUND, bool can_wait) {
  extended_log_msg m;
  m.logger_name = "k";
  m.payload = text;
  m.meta.set(microfmt::log::log_flag::can_wait, can_wait);
  return m;
}

using text_t = reloco::inline_string<128>;

struct LogStreamSink : ::testing::Test {};

text_t drain(sink_t &s) {
  text_t out;
  auto g = s.lock();
  EXPECT_TRUE(out.try_resize(g->ring().size()).has_value());
  const std::size_t n = g->read(reloco::span<char>(out.data(), out.size()));
  EXPECT_TRUE(out.try_resize(n).has_value());
  return out;
}

TEST_F(LogStreamSink, FormatsWithOwnerFormatter) {
  reloco::inline_ring_buffer<char, 64> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("hello", true));
  sink.log_impl(make_msg("x", true));
  EXPECT_EQ(drain(sink).view(), "k: hello\nk: x\n");
  EXPECT_EQ(sink.lock()->stats().written, 2U);
  EXPECT_EQ(sink.lock()->stats().written_bytes, 14U);
}

TEST_F(LogStreamSink, NoWaitEvictsOldestBytes) {
  reloco::inline_ring_buffer<char, 16> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("aaaaaa", false)); // 10 bytes
  sink.log_impl(make_msg("bbbbbb", false)); // needs 4 more bytes evicted
  EXPECT_EQ(sink.lock()->stats().overwritten_bytes, 4U);
  EXPECT_EQ(drain(sink).view(), "aaaaa\nk: bbbbbb\n");
}

TEST_F(LogStreamSink, CanWaitDropsWhenFullAndReportsFull) {
  reloco::inline_ring_buffer<char, 16> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("aaaaaa", true));
  EXPECT_TRUE(sink.full_impl(make_msg("bbbbbb", true)));
  sink.log_impl(make_msg("bbbbbb", true));
  EXPECT_EQ(sink.lock()->stats().dropped, 1U);
  EXPECT_EQ(drain(sink).view(), "k: aaaaaa\n");
  EXPECT_FALSE(sink.full_impl(make_msg("bbbbbb", true)));
}

TEST_F(LogStreamSink, OversizedRecordIsDropped) {
  reloco::inline_ring_buffer<char, 8> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("way too long", false));
  EXPECT_EQ(sink.lock()->stats().dropped, 1U);
  EXPECT_FALSE(sink.full_impl(make_msg("way too long", false)));
}

TEST_F(LogStreamSink, FormatterCannotExceedEstimate) {
  struct liar {
    std::size_t size(const extended_log_msg &) const noexcept { return 3; }
    void format(const extended_log_msg &, log_stream_writer &out) const noexcept { out.append("abcdef"); }
  };
  reloco::inline_ring_buffer<char, 16> ring;
  log_stream_sink<reloco::spin_lock, liar> sink(ring);
  sink.log_impl(make_msg("", true));
  EXPECT_EQ(sink.lock()->ring().size(), 3U);
}

TEST_F(LogStreamSink, WriterAsSinkFeedsMicrofmt) {
  struct fmt_format {
    std::size_t size(const extended_log_msg &) const noexcept { return 16; }
    void format(const extended_log_msg &m, log_stream_writer &out) const noexcept {
      const auto s = out.as_sink();
      microfmt::format_to(s, "[{}] {}\n", 42, m.payload);
    }
  };
  reloco::inline_ring_buffer<char, 64> ring;
  log_stream_sink<reloco::spin_lock, fmt_format> sink(ring);
  sink.log_impl(make_msg("hi", true));
  text_t out;
  {
    auto g = sink.lock();
    EXPECT_TRUE(out.try_resize(g->ring().size()).has_value());
    const std::size_t n = g->read(reloco::span<char>(out.data(), out.size()));
    EXPECT_TRUE(out.try_resize(n).has_value());
  }
  EXPECT_EQ(out.view(), "[42] hi\n");
}

TEST_F(LogStreamSink, SyncHookFiresPerRecord) {
  reloco::cell<int> calls{0};
  reloco::cell<std::size_t> last_bytes{0};
  reloco::cell<bool> last_was_empty{false};
  auto record = [&](const log_ring_sync_info &i) noexcept {
    calls.set(calls.get() + 1);
    last_bytes.set(i.frame_bytes);
    last_was_empty.set(i.was_empty);
  };
  reloco::inline_ring_buffer<char, 64> ring;
  sink_t sink(ring);
  sink.set_sync(log_ring_sync(record));
  sink.log_impl(make_msg("a", true));
  EXPECT_TRUE(last_was_empty.get());
  sink.log_impl(make_msg("bb", true));
  EXPECT_FALSE(last_was_empty.get());
  EXPECT_EQ(calls.get(), 2);
  EXPECT_EQ(last_bytes.get(), 6U);
}

// The ring is reached only through the guard; borrowing a sink from a temporary writer must not compile.
template <typename T>
concept ring_reachable = requires { std::declval<T &>().ring(); };
template <typename T>
concept as_sink_borrowable = requires { std::declval<T>().as_sink(); };
static_assert(!ring_reachable<sink_t> && ring_reachable<sink_t::state_type> && !as_sink_borrowable<log_stream_writer>);

} // namespace
