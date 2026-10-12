// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <structo/log_ring_sink.hpp>

#include <reloco/ring_buffer.hpp>
#include <reloco/spin_lock.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <source_location>
#include <string>

namespace {

using namespace structo;
using microfmt::log::extended_log_msg;
using microfmt::log::level;
using sink_t = log_ring_sink<reloco::spin_lock>;

extended_log_msg make_msg(const char *text, bool can_wait, level lvl = level::info) {
  extended_log_msg m;
  m.logger_name = "kern";
  m.loc = std::source_location::current();
  m.lvl = lvl;
  m.payload = text;
  m.meta.pid = 7;
  m.meta.tid = 9;
  m.meta.cpu = 2;
  m.meta.set(microfmt::log::log_flag::can_wait, can_wait);
  return m;
}

struct drained {
  log_ring_header hdr;
  std::string name, file, message;
};

bool pop(sink_t &s, drained &out) {
  s.lock().lock();
  bool got = false;
  auto r = s.read_one([&](const log_ring_header &h, log_ring_text t) {
    std::string all(t.size(), '\0');
    EXPECT_EQ(t.copy_to(0, reloco::span<char>(all.data(), all.size())), all.size());
    out.hdr = h;
    out.name = all.substr(0, h.name_len);
    out.file = all.substr(h.name_len, h.file_len);
    out.message = all.substr(h.name_len + h.file_len);
    got = true;
  });
  s.lock().unlock();
  return r.has_value() && *r && got;
}

TEST(LogRingSink, RoundTripsHeaderAndText) {
  reloco::inline_ring_buffer<char, 512> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("hello", true, level::warn));

  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.hdr.level(), level::warn);
  EXPECT_EQ(d.hdr.meta.tid, 9u);
  EXPECT_EQ(d.hdr.meta.cpu, 2u);
  EXPECT_EQ(d.hdr.seq, 0u);
  EXPECT_EQ(d.name, "kern");
  EXPECT_EQ(d.message, "hello");
  EXPECT_NE(d.file.find("test_log_ring_sink"), std::string::npos);
  EXPECT_TRUE(ring.empty());
}

TEST(LogRingSink, HeaderIsPackedAndRoundTripsMetadata) {
  reloco::inline_ring_buffer<char, 512> ring;
  sink_t sink(ring);
  auto m = make_msg("x", true);
  m.meta.cpu = microfmt::log::no_cpu;
  m.meta.set_user_flags(0x1234);
  sink.log_impl(m);
  EXPECT_LT(ring.size(), 100u); // a fixed-size struct header alone would be larger than this frame's header

  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.hdr.meta.cpu, microfmt::log::no_cpu);
  EXPECT_EQ(d.hdr.meta.user_flags(), 0x1234u);
  EXPECT_EQ(d.hdr.line, m.loc.line());
  EXPECT_EQ(d.hdr.column, m.loc.column());
  EXPECT_EQ(d.hdr.time.duration_since(m.time).as_nanos(), 0u);
  EXPECT_EQ(m.time.duration_since(d.hdr.time).as_nanos(), 0u);
}

TEST(LogRingSink, SpaceNeededMatchesFrameAndFullTracksFreeSpace) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  auto m = make_msg("0123456789", true);
  const std::size_t need = sink.space_needed(m);
  EXPECT_GT(need, log_ring_written_tag_size + 10);
  EXPECT_FALSE(sink.full_impl(m));

  sink.log_impl(m);
  EXPECT_EQ(ring.size(), need);
  sink.log_impl(m);
  EXPECT_TRUE(sink.full_impl(m)); // 200 bytes cannot hold a third frame
}

TEST(LogRingSink, CanWaitRecordIsDroppedWhenFullAndOldDataKept) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  auto m = make_msg("0123456789", true);
  sink.log_impl(m);
  sink.log_impl(m);
  sink.log_impl(m);
  EXPECT_EQ(sink.stats().written, 2u);
  EXPECT_EQ(sink.stats().dropped, 1u);
  EXPECT_EQ(sink.stats().overwritten_messages, 0u);
}

TEST(LogRingSink, NoWaitRecordEvictsWholeOldestFramesAndReportsThem) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  const std::size_t need = sink.space_needed(make_msg("0123456789", false));
  for (int i = 0; i < 5; ++i) {
    sink.log_impl(make_msg("0123456789", false));
  }
  EXPECT_EQ(sink.stats().written, 5u);
  EXPECT_EQ(sink.stats().dropped, 0u);
  EXPECT_EQ(sink.stats().overwritten_messages, 3u);
  EXPECT_EQ(sink.stats().overwritten_bytes, 3 * need);

  // The survivors are the newest two, and the reader can see the gap in seq.
  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.hdr.seq, 3u);
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.hdr.seq, 4u);
  EXPECT_FALSE(pop(sink, d));
}

TEST(LogRingSink, WrappedFramesDecodeCorrectly) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  drained d;
  for (int i = 0; i < 20; ++i) {
    const std::string text = "msg-" + std::to_string(i);
    sink.log_impl(make_msg(text.c_str(), false));
    ASSERT_TRUE(pop(sink, d));
    EXPECT_EQ(d.message, text);
  }
  EXPECT_EQ(sink.stats().corrupt, 0u);
}

TEST(LogRingSink, OversizedTextIsTruncatedToFitRing) {
  reloco::inline_ring_buffer<char, 160> ring;
  sink_t sink(ring);
  const std::string big(1000, 'x');
  sink.log_impl(make_msg(big.c_str(), false));
  EXPECT_EQ(sink.stats().truncated, 1u);
  EXPECT_LE(ring.size(), ring.capacity());

  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_LT(d.message.size(), big.size());
  EXPECT_EQ(d.hdr.text_len(), d.name.size() + d.file.size() + d.message.size());
}

TEST(LogRingSink, RingTooSmallForAnyFrameDropsRecord) {
  reloco::inline_ring_buffer<char, 16> ring;
  sink_t sink(ring);
  EXPECT_EQ(sink.space_needed(make_msg("x", false)), 0u);
  sink.log_impl(make_msg("x", false));
  EXPECT_EQ(sink.stats().dropped, 1u);
  EXPECT_TRUE(ring.empty());
}

struct sync_probe {
  int calls{0};
  int became_non_empty{0};
  std::size_t last_ring_size{0};
  std::size_t evicted{0};
};

TEST(LogRingSink, SyncHookRunsOncePerWriteWithRingState) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  sync_probe probe;
  sink.set_sync(log_ring_sync(&probe, [](void *ctx, const log_ring_sync_info &info) noexcept {
    auto &p = *static_cast<sync_probe *>(ctx);
    ++p.calls;
    p.became_non_empty += info.was_empty ? 1 : 0;
    p.last_ring_size = info.ring.size();
    p.evicted += info.evicted_messages;
  }));

  sink.log_impl(make_msg("0123456789", false));
  EXPECT_EQ(probe.calls, 1);
  EXPECT_EQ(probe.became_non_empty, 1);
  EXPECT_EQ(probe.last_ring_size, ring.size());

  sink.log_impl(make_msg("0123456789", false));
  EXPECT_EQ(probe.became_non_empty, 1); // no longer an empty -> non-empty edge
  sink.log_impl(make_msg("0123456789", false)); // evicts one
  EXPECT_EQ(probe.calls, 3);
  EXPECT_EQ(probe.evicted, 1u);

  sink.log_impl(make_msg("0123456789", true)); // can-wait on a full ring: dropped, no sync
  EXPECT_EQ(probe.calls, 3);
}

TEST(LogRingSink, WorksThroughExtendedLogSink) {
  reloco::inline_ring_buffer<char, 512> ring;
  sink_t sink(ring);
  microfmt::log::extended_log_sink s(log_ring_sink_tag<reloco::spin_lock>{}, sink, level::info);
  EXPECT_TRUE(s.can_report_full());
  s.log(make_msg("filtered", true, level::debug));
  s.log(make_msg("kept", true, level::err));

  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.message, "kept");
  EXPECT_FALSE(pop(sink, d));
}

TEST(LogRingSink, CorruptWrittenTagIsCountedAndSkipped) {
  reloco::inline_ring_buffer<char, 512> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("a", false));
  sink.log_impl(make_msg("b", false));
  // Flip the first frame's written tag (right after its packed header).
  const auto tag_at = ring.find('W');
  ASSERT_TRUE(tag_at.has_value());
  ring[*tag_at] = 0;

  drained d;
  ASSERT_TRUE(pop(sink, d) == false); // corrupt frame consumed, not delivered
  EXPECT_EQ(sink.stats().corrupt, 1u);
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.message, "b");
}

} // namespace
