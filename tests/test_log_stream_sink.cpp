// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <structo/log_stream_sink.hpp>

#include <reloco/ring_buffer.hpp>
#include <reloco/spin_lock.hpp>

#include <gtest/gtest.h>

#include <string>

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

extended_log_msg make_msg(const char *text, bool can_wait) {
  extended_log_msg m;
  m.logger_name = "k";
  m.payload = text;
  m.meta.set(microfmt::log::log_flag::can_wait, can_wait);
  return m;
}

std::string drain(sink_t &s) {
  s.lock().lock();
  std::string out(s.ring().size(), '\0');
  const std::size_t n = s.read(reloco::span<char>(out.data(), out.size()));
  s.lock().unlock();
  out.resize(n);
  return out;
}

TEST(LogStreamSink, FormatsWithOwnerFormatter) {
  reloco::inline_ring_buffer<char, 64> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("hello", true));
  sink.log_impl(make_msg("x", true));
  EXPECT_EQ(drain(sink), "k: hello\nk: x\n");
  EXPECT_EQ(sink.stats().written, 2U);
  EXPECT_EQ(sink.stats().written_bytes, 14U);
}

TEST(LogStreamSink, NoWaitEvictsOldestBytes) {
  reloco::inline_ring_buffer<char, 16> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("aaaaaa", false)); // 10 bytes
  sink.log_impl(make_msg("bbbbbb", false)); // needs 4 more bytes evicted
  EXPECT_EQ(sink.stats().overwritten_bytes, 4U);
  EXPECT_EQ(drain(sink), "aaaaa\nk: bbbbbb\n");
}

TEST(LogStreamSink, CanWaitDropsWhenFullAndReportsFull) {
  reloco::inline_ring_buffer<char, 16> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("aaaaaa", true));
  EXPECT_TRUE(sink.full_impl(make_msg("bbbbbb", true)));
  sink.log_impl(make_msg("bbbbbb", true));
  EXPECT_EQ(sink.stats().dropped, 1U);
  EXPECT_EQ(drain(sink), "k: aaaaaa\n");
  EXPECT_FALSE(sink.full_impl(make_msg("bbbbbb", true)));
}

TEST(LogStreamSink, OversizedRecordIsDropped) {
  reloco::inline_ring_buffer<char, 8> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("way too long", false));
  EXPECT_EQ(sink.stats().dropped, 1U);
  EXPECT_FALSE(sink.full_impl(make_msg("way too long", false)));
}

TEST(LogStreamSink, FormatterCannotExceedEstimate) {
  struct liar {
    std::size_t size(const extended_log_msg &) const noexcept { return 3; }
    void format(const extended_log_msg &, log_stream_writer &out) const noexcept { out.append("abcdef"); }
  };
  reloco::inline_ring_buffer<char, 16> ring;
  log_stream_sink<reloco::spin_lock, liar> sink(ring);
  sink.log_impl(make_msg("", true));
  sink.lock().lock();
  EXPECT_EQ(sink.ring().size(), 3U);
  sink.lock().unlock();
}

TEST(LogStreamSink, WriterAsSinkFeedsMicrofmt) {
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
  sink.lock().lock();
  std::string out(sink.ring().size(), '\0');
  out.resize(sink.read(reloco::span<char>(out.data(), out.size())));
  sink.lock().unlock();
  EXPECT_EQ(out, "[42] hi\n");
}

TEST(LogStreamSink, SyncHookFiresPerRecord) {
  static int calls;
  static std::size_t last_bytes;
  static bool last_was_empty;
  calls = 0;
  reloco::inline_ring_buffer<char, 64> ring;
  sink_t sink(ring);
  sink.set_sync(log_ring_sync(nullptr, [](void *, const log_ring_sync_info &i) noexcept {
    ++calls;
    last_bytes = i.frame_bytes;
    last_was_empty = i.was_empty;
  }));
  sink.log_impl(make_msg("a", true));
  EXPECT_TRUE(last_was_empty);
  sink.log_impl(make_msg("bb", true));
  EXPECT_FALSE(last_was_empty);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(last_bytes, 6U);
}

} // namespace
