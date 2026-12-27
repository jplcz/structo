// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <reloco/array.hpp>
#include <reloco/cell.hpp>

#include "test_cell.hpp"
#include <functional>
#include <structo/sim/bus.hpp>
#include <structo/sim/irq.hpp>
#include <structo/sim/reg_bank.hpp>
#include <structo/sim/timer_queue.hpp>

using reloco::error;
using namespace structo::sim;

namespace {

enum : std::size_t { STATUS, CTRL, IRQ, DOORBELL, NREGS };

constexpr reloco::array<reg_def, NREGS> kDefs{{
    {0x00, 0x1, 0xffff'ffff, 0, 0, 0, true, false},
    {0x04, 0x0, 0, 0, 0, 0x0000'ff00, false, false},
    {0x08, 0x0, 0, 0xffff'ffff, 0, 0, false, true},
    {0x0c, 0x0, 0, 0, 0, 0, false, true},
}};

struct block {
  reg_bank<NREGS> regs{kDefs};
  irq_out irq;
  reloco::cell<unsigned> doorbells{0};
  reloco::cell<unsigned> reads{0};

  bus_status access(std::uint64_t offset, txn &t) const noexcept { return regs.access(offset, t, *this); }
  void reset() const noexcept { regs.reset(); }
  std::uint32_t on_read(std::size_t, std::uint32_t v) const noexcept {
    reads.set(reads.get() + 1);
    return v;
  }
  std::uint32_t on_write(std::size_t index, std::uint32_t, std::uint32_t new_value, std::uint32_t) const noexcept {
    if (index == DOORBELL) {
      doorbells.set(doorbells.get() + 1);
      return 0;
    }
    if (index == IRQ)
      irq.set(new_value != 0);
    return new_value;
  }
};

class RegBankTest : public ::testing::Test {
protected:
  block blk_;
  reg_bank<NREGS> &regs_ = blk_.regs;

  [[nodiscard]] std::uint64_t rd(std::uint64_t off, unsigned size = 4) {
    txn t;
    t.address = off;
    t.size = static_cast<std::uint8_t>(size);
    EXPECT_EQ(blk_.access(off, t), bus_status::ok);
    return t.data;
  }
  bus_status wr(std::uint64_t off, std::uint64_t v, unsigned size = 4) {
    txn t;
    t.write = true;
    t.data = v;
    t.size = static_cast<std::uint8_t>(size);
    return blk_.access(off, t);
  }
};

} // namespace

TEST_F(RegBankTest, TableIsValidAndResetValuesApply) {
  EXPECT_TRUE(regs_.valid());
  EXPECT_EQ(rd(0x00), 1u);
  EXPECT_EQ(rd(0x04), 0u);
  EXPECT_EQ(blk_.reads.get(), 1u);
}

TEST_F(RegBankTest, ReadOnlyBitsIgnoreWrites) {
  EXPECT_EQ(wr(0x00, 0xdead'beef), bus_status::ok);
  EXPECT_EQ(rd(0x00), 1u);
}

TEST_F(RegBankTest, W1CAndHooks) {
  regs_.set_bits(IRQ, 0x5);
  EXPECT_EQ(rd(0x08), 5u);
  EXPECT_EQ(wr(0x08, 0x1), bus_status::ok);
  EXPECT_EQ(rd(0x08), 4u);
  EXPECT_TRUE(blk_.irq.level());
  EXPECT_EQ(wr(0x08, 0x4), bus_status::ok);
  EXPECT_FALSE(blk_.irq.level());
}

TEST_F(RegBankTest, WriteActionRegisterStoresNothing) {
  EXPECT_EQ(wr(0x0c, 0xff), bus_status::ok);
  EXPECT_EQ(blk_.doorbells.get(), 1u);
  EXPECT_EQ(rd(0x0c), 0u);
}

TEST_F(RegBankTest, SubWordAccessesMergeLanes) {
  EXPECT_EQ(wr(0x04, 0x1122'3344), bus_status::ok);
  EXPECT_EQ(rd(0x04, 2), 0x3344u);
  EXPECT_EQ(rd(0x06, 2), 0x1122u);
  EXPECT_EQ(rd(0x05, 1), 0x33u);
  EXPECT_EQ(wr(0x05, 0xaa, 1), bus_status::ok);
  EXPECT_EQ(rd(0x04), 0x1122'aa44u);
}

TEST_F(RegBankTest, SubWordW1COnlyTouchesItsLane) {
  regs_.set_value(IRQ, 0xffff'ffff);
  EXPECT_EQ(wr(0x09, 0x0f, 1), bus_status::ok);
  EXPECT_EQ(rd(0x08), 0xffff'f0ffu);
}

TEST_F(RegBankTest, QuadWordSplitsIntoTwoWords) {
  EXPECT_EQ(wr(0x04, 0x1111'2222'3333'4444ull, 8), bus_status::ok);
  EXPECT_EQ(rd(0x04), 0x3333'4444u);
  EXPECT_EQ(rd(0x08), 0u); // IRQ is W1C: value 0x11112222 written as 1s clears nothing
  EXPECT_EQ(rd(0x04, 8), 0x0000'0000'3333'4444ull);
}

TEST_F(RegBankTest, LockFreezesMaskedBitsUntilReset) {
  EXPECT_EQ(wr(0x04, 0xffff'ffff), bus_status::ok);
  regs_.lock();
  EXPECT_EQ(wr(0x04, 0), bus_status::ok);
  EXPECT_EQ(rd(0x04), 0x0000'ff00u);
  regs_.reset();
  EXPECT_FALSE(regs_.locked());
  EXPECT_EQ(rd(0x04), 0u);
}

TEST_F(RegBankTest, AlignmentAndStrictMode) {
  EXPECT_EQ(wr(0x05, 0, 4), bus_status::bad_access);
  EXPECT_EQ(wr(0x04, 0, 3), bus_status::bad_access);
  EXPECT_EQ(rd(0x40), 0u); // unmapped: RAZ/WI
  EXPECT_EQ(wr(0x40, 1), bus_status::ok);
  regs_.set_strict(true);
  txn t;
  t.size = 4;
  EXPECT_EQ(blk_.access(0x40, t), bus_status::bad_access);
}

TEST_F(RegBankTest, HardwareSideAccessors) {
  EXPECT_EQ(regs_.try_value(NREGS).error(), error::out_of_range);
  EXPECT_EQ(regs_.try_find(0x0c).value(), std::size_t{DOORBELL});
  EXPECT_EQ(regs_.try_find(0x44).error(), error::not_found);
  regs_.set_value(STATUS, 0x80);
  regs_.clear_bits(STATUS, 0x1);
  EXPECT_EQ(regs_.value(STATUS), 0x80u);
}

TEST(RegBankValidity, DetectsDuplicateAndMisalignedOffsets) {
  static constexpr reloco::array<reg_def, 2> dup{
      {{0x0, 0, 0, 0, 0, 0, false, false}, {0x0, 0, 0, 0, 0, 0, false, false}}};
  static constexpr reloco::array<reg_def, 1> mis{{{0x2, 0, 0, 0, 0, 0, false, false}}};
  EXPECT_FALSE(reg_bank<2>(dup).valid());
  EXPECT_FALSE(reg_bank<1>(mis).valid());
}

namespace {

struct filter_state {
  std::size_t guarded = 0;
  int faults = 0;
  bus_status last = bus_status::ok;
};

class BusTest : public ::testing::Test {
protected:
  block blk_a_, blk_b_;
  const reg_bank<NREGS> &regs_a_ = blk_a_.regs;
  const reg_bank<NREGS> &regs_b_ = blk_b_.regs;
  const test_cell<bus<4, 2>> fabric_{};
  const test_cell<filter_state> fs_{};
  // Filter: only secure initiators reach the guarded mapping.
  std::function<bool(const txn &, std::size_t)> secure_only_ = [this](const txn &t, std::size_t mapping) {
    return mapping != fs_->guarded || t.state == security_state::secure;
  };
  std::function<void(const txn &, bus_status)> on_fault_ = [this](const txn &, bus_status st) {
    ++fs_->faults;
    fs_->last = st;
  };

  void SetUp() override {
    ASSERT_TRUE(fabric_->try_map(0x1000, device(blk_a_, 0x100, "a")).has_value());
    const auto b = fabric_->try_map(0x2000, device(blk_b_, 0x100, "b"));
    ASSERT_TRUE(b.has_value());
    fs_->guarded = *b;
    ASSERT_TRUE(fabric_->try_add_filter(secure_only_).has_value());
    fabric_->set_fault_hook(on_fault_);
  }
};

} // namespace

TEST_F(BusTest, RoutesByAddress) {
  EXPECT_EQ(fabric_->write(0x1004, 4, 0x55), bus_status::ok);
  EXPECT_EQ(fabric_->read(0x1004, 4).value, 0x55u);
  EXPECT_EQ(regs_b_.value(CTRL), 0u);
  EXPECT_EQ(fabric_->write(0x2004, 4, 0x66), bus_status::ok);
  EXPECT_EQ(regs_b_.value(CTRL), 0x66u);
}

TEST_F(BusTest, FilterDeniesNonSecureAndFaultHookFires) {
  EXPECT_EQ(fabric_->read(0x2000, 4, security_state::non_secure).status, bus_status::denied);
  EXPECT_EQ(fs_->faults, 1);
  EXPECT_EQ(fs_->last, bus_status::denied);
  EXPECT_EQ(fabric_->read(0x1000, 4, security_state::non_secure).status, bus_status::ok);
  EXPECT_EQ(blk_b_.reads.get(), 0u);
}

TEST_F(BusTest, DecodeAndAccessErrors) {
  EXPECT_EQ(fabric_->read(0x3000, 4).status, bus_status::decode_error);
  EXPECT_EQ(fabric_->read(0x10fe, 4).status, bus_status::bad_access); // misaligned
  EXPECT_EQ(fabric_->read(0x10fc, 8).status, bus_status::bad_access); // 8-byte needs natural alignment on the bus
  EXPECT_EQ(fabric_->read(0x1000, 3).status, bus_status::bad_access);
  EXPECT_EQ(fabric_->read(0x1100, 4).status, bus_status::decode_error); // just past the window
  EXPECT_EQ(fs_->faults, 5);
}

TEST_F(BusTest, MappingValidation) {
  EXPECT_EQ(fabric_->try_map(0x1080, 0x100, device(blk_a_, 0x100)).error(), error::already_exists);
  EXPECT_EQ(fabric_->try_map(0x5000, 0, device(blk_a_, 0x100)).error(), error::invalid_argument);
  EXPECT_EQ(fabric_->try_map(0x5000, 0x10, device{}).error(), error::invalid_argument);
  EXPECT_EQ(fabric_->try_map(UINT64_MAX, 0x10, device(blk_a_, 0x100)).error(), error::out_of_range);
  EXPECT_TRUE(fabric_->try_map(0x4000, 0x10, device(blk_a_, 0x100)).has_value());
  EXPECT_TRUE(fabric_->try_map(0x5000, 0x10, device(blk_a_, 0x100)).has_value());
  EXPECT_EQ(fabric_->try_map(0x6000, 0x10, device(blk_a_, 0x100)).error(), error::capacity_exceeded);
  EXPECT_TRUE(fabric_->try_add_filter(secure_only_).has_value());
  EXPECT_EQ(fabric_->try_add_filter(secure_only_).error(), error::capacity_exceeded);
}

TEST_F(BusTest, ResetResetsDevicesAndNestedBusesRelativeDecode) {
  bus<2, 1> inner;
  ASSERT_TRUE(inner.try_map(0x40, device(blk_a_, 0x100)).has_value());
  bus<2, 1> outer;
  ASSERT_TRUE(outer.try_map(0x8000, make_device(inner, 0x1000, "inner")).has_value());
  EXPECT_EQ(outer.write(0x8000 + 0x40 + 0x4, 4, 0x77), bus_status::ok);
  EXPECT_EQ(regs_a_.value(CTRL), 0x77u);
  EXPECT_EQ(outer.read(0x8000 + 0x10, 4).status, bus_status::decode_error);
  outer.reset();
  EXPECT_EQ(regs_a_.value(CTRL), 0u);
}

TEST(IrqOut, ReportsChangesOnly) {
  struct rec {
    reloco::cell<int> calls{0};
    reloco::cell<bool> last{false};
  };
  const rec r;
  irq_out line;
  line.set(true);
  auto sink = [&r](bool l) noexcept {
    r.calls.set(r.calls.get() + 1);
    r.last.set(l);
  };
  line.connect(sink);
  EXPECT_EQ(r.calls.get(), 1); // connect replays a high level
  line.set(true);
  EXPECT_EQ(r.calls.get(), 1);
  line.set(false);
  EXPECT_EQ(r.calls.get(), 2);
  line.pulse();
  EXPECT_EQ(r.calls.get(), 4);
  EXPECT_FALSE(line.level());
  line.disconnect();
  line.set(true);
  EXPECT_EQ(r.calls.get(), 4);
}

namespace {

struct tick_log {
  reloco::array<std::uint64_t, 16> at{};
  reloco::array<int, 16> ids{};
  std::size_t n = 0;
};
struct tick_ctx {
  tick_log &log;
  int id;
  void operator()(std::uint64_t now) noexcept {
    log.at[log.n] = now;
    log.ids[log.n++] = id;
  }
};

class TimerTest : public ::testing::Test {
protected:
  const test_cell<timer_queue<3>> q_{};
  const test_cell<tick_log> log_{};
  tick_ctx a_{*log_, 1}, b_{*log_, 2}, c_{*log_, 3};
};

} // namespace

TEST_F(TimerTest, FiresInDeadlineOrderWithTiesInScheduleOrder) {
  ASSERT_TRUE(q_->try_schedule(30, a_).has_value());
  ASSERT_TRUE(q_->try_schedule(10, b_).has_value());
  ASSERT_TRUE(q_->try_schedule(10, c_).has_value());
  EXPECT_EQ(q_->try_next_deadline().value(), 10u);
  EXPECT_EQ(q_->advance(20), 2u);
  EXPECT_EQ(q_->now(), 20u);
  EXPECT_EQ(log_->ids[0], 2);
  EXPECT_EQ(log_->ids[1], 3);
  EXPECT_EQ(q_->advance(10), 1u);
  EXPECT_EQ(log_->at[2], 30u);
  EXPECT_EQ(q_->pending_count(), 0u);
  EXPECT_EQ(q_->try_next_deadline().error(), error::not_found);
}

TEST_F(TimerTest, PeriodicAndCancel) {
  const auto h = q_->try_schedule(10, a_, 10);
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(q_->advance(35), 3u);
  EXPECT_EQ(log_->at[2], 30u);
  EXPECT_TRUE(q_->cancel(*h).has_value());
  EXPECT_EQ(q_->cancel(*h).error(), error::not_found); // stale
  EXPECT_FALSE(q_->pending(*h));
  EXPECT_EQ(q_->advance(100), 0u);
}

TEST_F(TimerTest, CapacityAndStaleHandleDoesNotAliasReusedSlot) {
  const auto h1 = q_->try_schedule(5, a_);
  ASSERT_TRUE(h1.has_value());
  ASSERT_TRUE(q_->try_schedule(5, a_).has_value());
  ASSERT_TRUE(q_->try_schedule(5, a_).has_value());
  EXPECT_EQ(q_->try_schedule(5, a_).error(), error::capacity_exceeded);
  (void)q_->advance(5);
  const auto h2 = q_->try_schedule(5, b_);
  ASSERT_TRUE(h2.has_value());
  EXPECT_EQ(q_->cancel(*h1).error(), error::not_found);
  EXPECT_TRUE(q_->pending(*h2));
}

namespace {
struct chain {
  const timer_queue<2> &q;
  int fired = 0;
  void operator()(std::uint64_t) noexcept {
    if (++fired < 3)
      RELOCO_UNSAFE("the test drains the queue before the chain goes") {
        (void)q.try_schedule(10, timer_fn(test_pin(*this)));
      }
  }
};
} // namespace

TEST(TimerReentrancy, CallbackMayScheduleWithinSameAdvance) {
  timer_queue<2> q;
  chain ch{q};
  RELOCO_UNSAFE("the queue is drained below") { ASSERT_TRUE(q.try_schedule(10, timer_fn(test_pin(ch))).has_value()); }
  EXPECT_EQ(q.advance(100), 3u);
  EXPECT_EQ(ch.fired, 3);
  EXPECT_EQ(q.step(), 0u);
}
