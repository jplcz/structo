// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "scoped_threads.hpp"
#include <structo/trace_buffer.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace {

struct test_trace_traits {
  static constexpr std::size_t max_cpus = 4;
  static inline thread_local std::uint32_t cpu = 0;
  static inline std::atomic<std::uint64_t> clock{0};
  static std::uint32_t current_cpu() noexcept { return cpu; }
  static std::uint64_t timestamp() noexcept { return clock.fetch_add(1, std::memory_order_relaxed) + 1; }
};

using test_buffer = structo::trace_buffer<test_trace_traits, 8>;

void append(void *ctx, microfmt::string_view sv) noexcept {
  RELOCO_UNSAFE("every sink here is made with the address of its string") {
    static_cast<std::string *>(ctx)->append(sv.data(), sv.size());
  }
}

std::string text_of(const structo::trace_record &r, reloco::span<const structo::trace_event_desc> events,
                    std::uint64_t clock_hz = 0) {
  std::string out;
  microfmt::format_to(microfmt::sink{&out, append}, "{}", structo::trace_text{r, events, clock_hz});
  return out;
}

structo::trace_record make_record(std::uint64_t ts, std::uint32_t event = 0) {
  structo::trace_record r{};
  r.timestamp = ts;
  r.event = event;
  r.arg_count = 1;
  r.args[0] = ts * 10;
  return r;
}

constexpr structo::trace_event ev_irq{0, 0};
constexpr structo::trace_event ev_switch{1, 1};
const reloco::array<structo::trace_event_desc, 2> events = {{
    {"irq_entry", "irq={}", {}},
    {"sched_switch",
     "prev={} next={:#x} prio={}",
     {structo::trace_arg_kind::unsigned_int, structo::trace_arg_kind::unsigned_int,
      structo::trace_arg_kind::signed_int}},
}};

class TraceRingTest : public ::testing::Test {
protected:
  structo::trace_ring<4> ring;
};

TEST_F(TraceRingTest, ReadsBackInOrderThenReportsEmpty) {
  structo::trace_cursor c = ring.oldest();
  structo::trace_record r;
  EXPECT_EQ(ring.read(c, r), structo::trace_read::empty);
  ring.write(make_record(1));
  ring.write(make_record(2));
  ASSERT_EQ(ring.read(c, r), structo::trace_read::record);
  EXPECT_EQ(r.timestamp, 1U);
  EXPECT_EQ(r.args[0], 10U);
  ASSERT_EQ(ring.read(c, r), structo::trace_read::record);
  EXPECT_EQ(r.timestamp, 2U);
  EXPECT_EQ(ring.read(c, r), structo::trace_read::empty);
  EXPECT_EQ(c.lost, 0U);
}

TEST_F(TraceRingTest, OverwritesOldestAndCountsWhatTheReaderLost) {
  structo::trace_cursor c = ring.oldest();
  for (std::uint64_t i = 1; i <= 10; ++i) {
    ring.write(make_record(i));
  }
  structo::trace_record r;
  ASSERT_EQ(ring.read(c, r), structo::trace_read::record);
  EXPECT_EQ(r.timestamp, 7U);
  EXPECT_EQ(c.lost, 6U);
  EXPECT_EQ(ring.written(), 10U);
  EXPECT_EQ(ring.oldest().next, 6U);
}

TEST_F(TraceRingTest, NewestCursorSkipsHistory) {
  ring.write(make_record(1));
  structo::trace_cursor c = ring.newest();
  structo::trace_record r;
  EXPECT_EQ(ring.read(c, r), structo::trace_read::empty);
  ring.write(make_record(2));
  ASSERT_EQ(ring.read(c, r), structo::trace_read::record);
  EXPECT_EQ(r.timestamp, 2U);
}

class TraceBufferTest : public ::testing::Test {
protected:
  void SetUp() override {
    test_trace_traits::cpu = 0;
    test_trace_traits::clock.store(0);
  }
  test_buffer buffer;
};

TEST_F(TraceBufferTest, EmitStoresArgumentsCpuAndTimestamp) {
  enum class prio : int { low = -3 };
  int object = 0;
  test_trace_traits::cpu = 2;
  buffer.emit(ev_switch, 12U, true, prio::low, &object);
  structo::trace_cursor c = buffer.ring(2).oldest();
  structo::trace_record r;
  ASSERT_EQ(buffer.ring(2).read(c, r), structo::trace_read::record);
  EXPECT_EQ(r.event, 1U);
  EXPECT_EQ(r.cpu, 2U);
  EXPECT_EQ(r.timestamp, 1U);
  EXPECT_EQ(r.arg_count, 4U);
  EXPECT_EQ(r.args[0], 12U);
  EXPECT_EQ(r.args[1], 1U);
  EXPECT_EQ(static_cast<std::int64_t>(r.args[2]), -3);
  EXPECT_EQ(r.args[3], static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&object)));
}

TEST_F(TraceBufferTest, CategoriesGateEvents) {
  buffer.disable(1);
  EXPECT_FALSE(buffer.enabled(1));
  buffer.emit(ev_switch, 1);
  buffer.emit(ev_irq, 2);
  EXPECT_EQ(buffer.ring(0).written(), 1U);
  buffer.enable(1);
  buffer.emit(ev_switch, 3);
  EXPECT_EQ(buffer.ring(0).written(), 2U);
  buffer.set_enabled_categories(0);
  buffer.emit(ev_irq, 4);
  EXPECT_EQ(buffer.ring(0).written(), 2U);
  EXPECT_FALSE(buffer.enabled(64));

  test_buffer only_irq(std::uint64_t{1} << 0);
  only_irq.emit(ev_switch, 1);
  only_irq.emit(ev_irq, 1);
  EXPECT_EQ(only_irq.ring(0).written(), 1U);
}

TEST_F(TraceBufferTest, OutOfRangeCpuIsDroppedAndCounted) {
  test_trace_traits::cpu = 4;
  buffer.emit(ev_irq, 1);
  EXPECT_EQ(buffer.dropped(), 1U);
}

TEST_F(TraceBufferTest, MergeReaderOrdersByTimestampAcrossCpus) {
  for (std::uint32_t i = 0; i < 6; ++i) {
    test_trace_traits::cpu = (i * 3) % 4; // 0 3 2 1 0 3
    buffer.emit(ev_irq, i);
  }
  structo::trace_merge_reader reader(buffer);
  structo::trace_record r;
  for (std::uint64_t expected = 1; expected <= 6; ++expected) {
    ASSERT_EQ(reader.next(r), structo::trace_read::record);
    EXPECT_EQ(r.timestamp, expected);
    EXPECT_EQ(r.args[0], expected - 1);
  }
  EXPECT_EQ(reader.next(r), structo::trace_read::empty);
  EXPECT_EQ(reader.lost(), 0U);

  structo::trace_merge_reader from_now(buffer, true);
  EXPECT_EQ(from_now.next(r), structo::trace_read::empty);
  buffer.emit(ev_irq, 99);
  ASSERT_EQ(from_now.next(r), structo::trace_read::record);
  EXPECT_EQ(r.args[0], 99U);
}

TEST_F(TraceBufferTest, MergeReaderReportsLostRecords) {
  for (int i = 0; i < 20; ++i) {
    buffer.emit(ev_irq, i); // 8 slots on CPU 0
  }
  structo::trace_merge_reader reader(buffer, false);
  structo::trace_cursor stale{}; // a reader that started before the ring wrapped
  structo::trace_record r;
  ASSERT_EQ(buffer.ring(0).read(stale, r), structo::trace_read::record);
  EXPECT_EQ(stale.lost, 12U);
  EXPECT_EQ(r.args[0], 12U);
  int n = 0;
  while (reader.next(r) == structo::trace_read::record) {
    ++n;
  }
  EXPECT_EQ(n, 8);
  EXPECT_EQ(reader.lost(), 0U); // it started at the oldest record still held
}

class TraceTextTest : public ::testing::Test {};

TEST_F(TraceTextTest, FormatsWithEventTable) {
  structo::trace_record r{};
  r.timestamp = 12000345;
  r.cpu = 1;
  r.event = 1;
  r.arg_count = 3;
  r.args = {12, 255, static_cast<std::uint64_t>(std::int64_t{-5})};
  EXPECT_EQ(text_of(r, events), "[001] 12000345: sched_switch: prev=12 next=0xff prio=-5");
  EXPECT_EQ(text_of(r, events, 1000000), "[001] 12.000345: sched_switch: prev=12 next=0xff prio=-5");
}

TEST_F(TraceTextTest, UnknownEventsShowTheirArgumentsInHex) {
  structo::trace_record r{};
  r.event = 17;
  r.arg_count = 2;
  r.args = {1, 255, 0, 0};
  EXPECT_EQ(text_of(r, events), "[000] 0: event 17: 0x1 0xff");
}

class TraceFileTest : public ::testing::Test {
protected:
  static reloco::span<const std::byte> bytes_of(const std::string &s RELOCO_LIFETIMEBOUND) {
    return reloco::span<const char>(s).as_bytes();
  }
};

TEST_F(TraceFileTest, RoundTripsThroughBytes) {
  test_trace_traits::clock.store(0);
  test_buffer buffer;
  test_trace_traits::cpu = 1;
  buffer.emit(ev_switch, 1, 2, -3);
  test_trace_traits::cpu = 0;
  buffer.emit(ev_irq, 9);
  structo::trace_merge_reader reader(buffer);
  std::string file;
  EXPECT_EQ(structo::write_trace_file(microfmt::sink{&file, append}, reader, 1000, 4), 2U);
  EXPECT_EQ(file.size(), structo::trace_file_header_size + 2 * structo::trace_file_record_size);
  EXPECT_EQ(file.substr(0, 8), "STRCTRC1");

  file.append(5, '\0'); // a torn final record is ignored
  auto parsed = structo::trace_file::parse(bytes_of(file));
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->clock_hz(), 1000U);
  EXPECT_EQ(parsed->cpu_count(), 4U);
  ASSERT_EQ(parsed->size(), 2U);
  auto first = parsed->at(0);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(text_of(*first, events), "[001] 1: sched_switch: prev=1 next=0x2 prio=-3");
  auto second = parsed->at(1);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(text_of(*second, events), "[000] 2: irq_entry: irq=9");
  EXPECT_FALSE(parsed->at(2).has_value());
}

TEST_F(TraceFileTest, RejectsBadHeaders) {
  std::string file;
  structo::write_trace_file_header(microfmt::sink{&file, append}, 0, 1);
  file.at(0) = 'X';
  auto bad_magic = structo::trace_file::parse(bytes_of(file));
  ASSERT_FALSE(bad_magic.has_value());
  EXPECT_EQ(bad_magic.error(), reloco::error::invalid_argument);

  const std::string head = file.substr(0, 20);
  auto truncated = structo::trace_file::parse(bytes_of(head));
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(truncated.error(), reloco::error::out_of_bounds);
}

// Several writers per ring (one ring shared by two threads, like an interrupt nesting on a CPU) and a concurrent
// reader: every record read must be whole, and each writer's records must appear in order.
class TraceConcurrencyTest : public ::testing::Test {};

TEST_F(TraceConcurrencyTest, ConcurrentWritersAndReaderNeverSeeTornRecords) {
  static test_buffer buffer;
  constexpr int writers = 6;
  constexpr std::uint64_t per_writer = 20000;
  std::atomic<int> running{writers};
  structo::trace_merge_reader reader(buffer); // before any writer, so every overwrite is counted
  std::uint64_t checked = 0;
  bool torn = false;
  bool out_of_order = false;
  reloco::array<std::uint64_t, writers> last_seen{};
  reloco::array<bool, writers> seen_any{};
  with_threads([&](scoped_threads &threads) {
    for (int w = 0; w < writers; ++w) {
      threads.spawn([w, &running]() noexcept {
        test_trace_traits::cpu = static_cast<std::uint32_t>(w % 3); // CPUs 0-2, two writers each
        for (std::uint64_t i = 0; i < per_writer; ++i) {
          buffer.emit(ev_irq, w, i, i ^ 0x5a5a5a5aULL, ~i);
        }
        running.fetch_sub(1);
      });
    }
    structo::trace_record r;
    for (;;) {
      const bool done = running.load() == 0;
      const structo::trace_read got = reader.next(r);
      if (got == structo::trace_read::record) {
        const std::size_t w = static_cast<std::size_t>(r.args[0]);
        const std::uint64_t i = r.args[1];
        torn = torn || w >= writers || r.args[2] != (i ^ 0x5a5a5a5aULL) || r.args[3] != ~i || r.arg_count != 4 ||
               r.cpu != w % 3;
        if (w < writers) {
          out_of_order = out_of_order || (seen_any[w] && i <= last_seen[w]);
          last_seen[w] = i;
          seen_any[w] = true;
        }
        ++checked;
      } else if (done && got == structo::trace_read::empty) {
        break;
      }
    }
  });
  EXPECT_FALSE(torn);
  EXPECT_FALSE(out_of_order);
  EXPECT_GT(checked, 0U);
  EXPECT_EQ(checked + reader.lost(), writers * per_writer);
}

} // namespace
