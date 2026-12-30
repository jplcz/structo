// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"

#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <structo/log_ring_sink.hpp>

#include <reloco/cell.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/ring_buffer.hpp>
#include <reloco/spin_lock.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <reloco/call_location.hpp>

namespace {

using namespace structo;
using microfmt::log::extended_log_msg;
using microfmt::log::level;
using sink_t = log_ring_sink<reloco::spin_lock>;

extended_log_msg make_msg(reloco::string_view text RELOCO_LIFETIMEBOUND, bool can_wait, level lvl = level::info) {
  extended_log_msg m;
  m.logger_name = "kern";
  m.loc = reloco::call_location_ref::current();
  m.lvl = lvl;
  m.payload = text;
  m.meta.pid = 7;
  m.meta.tid = 9;
  m.meta.cpu = 2;
  m.meta.set(microfmt::log::log_flag::can_wait, can_wait);
  return m;
}

using text_t = reloco::inline_string<1100>;

struct LogRingSink : ::testing::Test {};

struct drained {
  log_ring_header hdr;
  text_t name, file, message;
};

bool pop(sink_t &s, drained &out) {
  bool got = false;
  auto r = s.lock()->read_one([&](const log_ring_header &h, log_ring_text t) {
    out.hdr = h;
    text_t all;
    EXPECT_TRUE(all.try_resize(t.size()).has_value());
    EXPECT_EQ(t.copy_to(0, reloco::span<char>(all.data(), all.size())), all.size());
    const microfmt::string_view v = all.view();
    EXPECT_TRUE(out.name.try_assign(v.substr(0, h.name_len)).has_value());
    EXPECT_TRUE(out.file.try_assign(v.substr(h.name_len, h.file_len)).has_value());
    EXPECT_TRUE(out.message.try_assign(v.substr(h.name_len + h.file_len)).has_value());
    got = true;
  });
  return r.has_value() && *r && got;
}

TEST_F(LogRingSink, RoundTripsHeaderAndText) {
  reloco::inline_ring_buffer<char, 512> ring;
  sink_t sink(ring);
  sink.log_impl(make_msg("hello", true, level::warn));

  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.hdr.level(), level::warn);
  EXPECT_EQ(d.hdr.meta.tid, 9u);
  EXPECT_EQ(d.hdr.meta.cpu, 2u);
  EXPECT_EQ(d.hdr.seq, 0u);
  EXPECT_EQ(d.name.view(), "kern");
  EXPECT_EQ(d.message.view(), "hello");
  EXPECT_NE(d.file.find("test_log_ring_sink"), microfmt::string_view::npos);
  EXPECT_TRUE(ring.empty());
}

TEST_F(LogRingSink, HeaderIsPackedAndRoundTripsMetadata) {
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
  ASSERT_TRUE(m.loc.has_value());
  EXPECT_EQ(d.hdr.line, static_cast<std::uint32_t>(m.loc.value().line));
  EXPECT_EQ(d.hdr.column, 0u);
  EXPECT_EQ(d.hdr.time.duration_since(m.time).as_nanos(), 0u);
  EXPECT_EQ(m.time.duration_since(d.hdr.time).as_nanos(), 0u);
}

TEST_F(LogRingSink, SpaceNeededMatchesFrameAndFullTracksFreeSpace) {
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

TEST_F(LogRingSink, CanWaitRecordIsDroppedWhenFullAndOldDataKept) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  auto m = make_msg("0123456789", true);
  sink.log_impl(m);
  sink.log_impl(m);
  sink.log_impl(m);
  EXPECT_EQ(sink.lock()->stats().written, 2u);
  EXPECT_EQ(sink.lock()->stats().dropped, 1u);
  EXPECT_EQ(sink.lock()->stats().overwritten_messages, 0u);
}

TEST_F(LogRingSink, NoWaitRecordEvictsWholeOldestFramesAndReportsThem) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  const std::size_t need = sink.space_needed(make_msg("0123456789", false));
  for (int i = 0; i < 5; ++i) {
    sink.log_impl(make_msg("0123456789", false));
  }
  EXPECT_EQ(sink.lock()->stats().written, 5u);
  EXPECT_EQ(sink.lock()->stats().dropped, 0u);
  EXPECT_EQ(sink.lock()->stats().overwritten_messages, 3u);
  EXPECT_EQ(sink.lock()->stats().overwritten_bytes, 3 * need);

  // The survivors are the newest two, and the reader can see the gap in seq.
  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.hdr.seq, 3u);
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.hdr.seq, 4u);
  EXPECT_FALSE(pop(sink, d));
}

TEST_F(LogRingSink, WrappedFramesDecodeCorrectly) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  drained d;
  for (int i = 0; i < 20; ++i) {
    reloco::inline_string<16> text;
    EXPECT_TRUE(text.try_append("msg-").has_value());
    if (i >= 10) {
      EXPECT_TRUE(text.try_push_back('1').has_value());
    }
    EXPECT_TRUE(text.try_push_back(static_cast<char>('0' + i % 10)).has_value());
    sink.log_impl(make_msg(text.view(), false));
    ASSERT_TRUE(pop(sink, d));
    EXPECT_EQ(d.message.view(), text.view());
  }
  EXPECT_EQ(sink.lock()->stats().corrupt, 0u);
}

TEST_F(LogRingSink, OversizedTextIsTruncatedToFitRing) {
  reloco::inline_ring_buffer<char, 160> ring;
  sink_t sink(ring);
  text_t big;
  EXPECT_TRUE(big.try_resize(1000, 'x').has_value());
  sink.log_impl(make_msg(big.view(), false));
  EXPECT_EQ(sink.lock()->stats().truncated, 1u);
  EXPECT_LE(ring.size(), ring.capacity());

  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_LT(d.message.size(), big.size());
  EXPECT_EQ(d.hdr.text_len(), d.name.size() + d.file.size() + d.message.size());
}

TEST_F(LogRingSink, RingTooSmallForAnyFrameDropsRecord) {
  reloco::inline_ring_buffer<char, 16> ring;
  sink_t sink(ring);
  EXPECT_EQ(sink.space_needed(make_msg("x", false)), 0u);
  sink.log_impl(make_msg("x", false));
  EXPECT_EQ(sink.lock()->stats().dropped, 1u);
  EXPECT_TRUE(ring.empty());
}

struct sync_probe {
  reloco::cell<int> calls{0};
  reloco::cell<int> became_non_empty{0};
  reloco::cell<std::size_t> last_ring_size{0};
  reloco::cell<std::size_t> evicted{0};
  void operator()(const log_ring_sync_info &info) const noexcept {
    calls.set(calls.get() + 1);
    became_non_empty.set(became_non_empty.get() + (info.was_empty ? 1 : 0));
    last_ring_size.set(info.ring.size());
    evicted.set(evicted.get() + info.evicted_messages);
  }
};

TEST_F(LogRingSink, SyncHookRunsOncePerWriteWithRingState) {
  reloco::inline_ring_buffer<char, 200> ring;
  sink_t sink(ring);
  sync_probe probe;
  sink.set_sync(log_ring_sync(probe));

  sink.log_impl(make_msg("0123456789", false));
  EXPECT_EQ(probe.calls.get(), 1);
  EXPECT_EQ(probe.became_non_empty.get(), 1);
  EXPECT_EQ(probe.last_ring_size.get(), ring.size());

  sink.log_impl(make_msg("0123456789", false));
  EXPECT_EQ(probe.became_non_empty.get(), 1);   // no longer an empty -> non-empty edge
  sink.log_impl(make_msg("0123456789", false)); // evicts one
  EXPECT_EQ(probe.calls.get(), 3);
  EXPECT_EQ(probe.evicted.get(), 1u);

  sink.log_impl(make_msg("0123456789", true)); // can-wait on a full ring: dropped, no sync
  EXPECT_EQ(probe.calls.get(), 3);
}

TEST_F(LogRingSink, WorksThroughExtendedLogSink) {
  reloco::inline_ring_buffer<char, 512> ring;
  sink_t sink(ring);
  microfmt::log::extended_log_sink s(log_ring_sink_tag<reloco::spin_lock>{}, sink, level::info);
  EXPECT_TRUE(s.can_report_full());
  s.log(make_msg("filtered", true, level::debug));
  s.log(make_msg("kept", true, level::err));

  drained d;
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.message.view(), "kept");
  EXPECT_FALSE(pop(sink, d));
}

TEST_F(LogRingSink, CorruptWrittenTagIsCountedAndSkipped) {
  const test_cell<reloco::inline_ring_buffer<char, 512>> ring{};
  sink_t sink(*ring);
  sink.log_impl(make_msg("a", false));
  sink.log_impl(make_msg("b", false));
  // Flip the first frame's written tag (right after its packed header, whose time may have a 'W' too).
  const auto is_tag = [&ring](std::size_t at) {
    for (std::size_t i = 0; i < log_ring_written_tag_size; ++i) {
      if (reloco::saturating_sum(at, i) >= ring->size() || (*ring)[at + i] != log_ring_written_tag[i]) {
        return false;
      }
    }
    return true;
  };
  auto tag_at = ring->find('W');
  while (tag_at.has_value() && !is_tag(*tag_at)) {
    tag_at = ring->find('W', *tag_at + 1);
  }
  ASSERT_TRUE(tag_at.has_value());
  (*ring)[*tag_at] = 0;

  drained d;
  ASSERT_TRUE(pop(sink, d) == false); // corrupt frame consumed, not delivered
  EXPECT_EQ(sink.lock()->stats().corrupt, 1u);
  ASSERT_TRUE(pop(sink, d));
  EXPECT_EQ(d.message.view(), "b");
}

// The ring and the counters are reached only through the guard: the sink itself has no unguarded accessors.
template <typename T>
concept ring_reachable = requires { std::declval<T &>().ring(); };
template <typename T>
concept stats_reachable = requires { std::declval<T &>().stats(); };
static_assert(!ring_reachable<sink_t> && !stats_reachable<sink_t>);
static_assert(ring_reachable<sink_t::state_type> && stats_reachable<sink_t::state_type>);

} // namespace
