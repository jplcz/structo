// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <reloco/cell.hpp>
#include <reloco/mem.hpp>

#include "test_global.hpp"
#include <reloco/lifetime.hpp>
#include <structo/callout.hpp>

#include <atomic>

namespace {

using namespace structo;

// --------------------------------------------------------------------
// A fake, single-slot "callout subsystem": `submit` just records the
// submitted object/period into a static slot instead of a real
// wheel/queue, and exposes `simulate_fire` as a test-only door into the
// otherwise-private `async_kernel_object::fire()`, standing in for
// whatever real wheel-sweep/interrupt context a genuine subsystem would
// call it from.
// --------------------------------------------------------------------
struct fake_callout_subsystem {
  static inline const test_global<void *> pending_obj;
  static inline void (*pending_fire)(void *) = nullptr;
  static inline const test_global<reloco::duration> last_period{reloco::duration{}};
  static inline std::atomic<int> submit_calls{0};
  static inline std::atomic<int> cancel_calls{0};

  static void reset_counters() {
    RELOCO_UNSAFE("only this thread uses the pending callout, which outlives its fire") {
      pending_obj.get() = nullptr;
      pending_fire = nullptr;
      last_period.get() = reloco::duration{};
      submit_calls = 0;
      cancel_calls = 0;
    }
  }

  template <typename Obj> static reloco::result<void> submit(Obj &self, reloco::duration period) noexcept {
    RELOCO_UNSAFE("only this thread uses the pending callout, which outlives its fire") {
      ++submit_calls;
      pending_obj.get() = reloco::unsafe_unbound(&self);
      pending_fire = [](void *ctx) noexcept { static_cast<Obj *>(ctx)->fire(); };
      last_period.get() = period;
      return {};
    }
  }

  template <typename Obj> static reloco::result<void> cancel(Obj &self) noexcept {
    RELOCO_UNSAFE("only this thread uses the pending callout, which outlives its fire") {
      ++cancel_calls;
      if (pending_obj.get() == &self)
        pending_obj.get() = nullptr;
      return {};
    }
  }

  // Test-only door into the private `async_kernel_object::fire()`,
  // standing in for whatever real wheel-sweep/interrupt context a
  // genuine subsystem would call it from.
  static void simulate_fire() noexcept {
    RELOCO_UNSAFE("only this thread uses the pending callout, which outlives its fire") {
      if (pending_fire != nullptr)
        pending_fire(pending_obj.get());
    }
  }
};

using fake_callout = callout<fake_callout_subsystem>;

void fire(fake_callout &) { fake_callout_subsystem::simulate_fire(); }

class CalloutTest : public ::testing::Test {
protected:
  void SetUp() override { fake_callout_subsystem::reset_counters(); }
};

TEST_F(CalloutTest, DefaultConstructedIsInactiveAndNotPending) {
  fake_callout co;
  EXPECT_FALSE(co.active());
  EXPECT_FALSE(co.pending());
  EXPECT_FALSE(co.firing());
}

TEST_F(CalloutTest, ResetCallsSubsystemSubmitAndSetsActivePending) {
  RELOCO_UNSAFE("only this thread uses the pending callout, which outlives its fire") {
    std::atomic<int> calls{0};
    fake_callout co;

    auto r = co.reset(reloco::duration::from_millis(10), [&calls](fake_callout &) noexcept { ++calls; });
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(co.active());
    EXPECT_TRUE(co.pending());
    EXPECT_EQ(fake_callout_subsystem::submit_calls, 1);
    EXPECT_EQ(fake_callout_subsystem::last_period.get().as_millis(), 10u);
    EXPECT_EQ(calls, 0);

    ASSERT_TRUE(co.drain().has_value());
  }
}

TEST_F(CalloutTest, FireInvokesCallbackWithCalloutReference) {
  const reloco::cell<fake_callout *> seen{nullptr};
  fake_callout co;
  ASSERT_TRUE(co.reset(reloco::duration::from_millis(1), [&seen](fake_callout &self) noexcept {
                  seen.set(&self);
                }).has_value());

  fire(co);

  EXPECT_EQ(seen.get(), &co);
  EXPECT_FALSE(co.pending());
  EXPECT_FALSE(co.firing());
}

TEST_F(CalloutTest, DeactivateSkipsCallbackButStillClearsPendingOnFire) {
  std::atomic<int> calls{0};
  fake_callout co;
  ASSERT_TRUE(co.reset(reloco::duration::from_millis(1), [&calls](fake_callout &) noexcept { ++calls; }).has_value());

  co.deactivate();
  EXPECT_FALSE(co.active());
  EXPECT_TRUE(co.pending());

  fire(co);

  EXPECT_EQ(calls, 0);
  EXPECT_FALSE(co.pending());
}

TEST_F(CalloutTest, StopReturnsTrueAndCallsSubsystemCancelWhenPending) {
  fake_callout co;
  ASSERT_TRUE(co.reset(reloco::duration::from_millis(1), [](fake_callout &) noexcept {}).has_value());

  auto r = co.stop();
  ASSERT_TRUE(r.has_value());
  EXPECT_TRUE(r.value());
  EXPECT_EQ(fake_callout_subsystem::cancel_calls, 1);
  EXPECT_FALSE(co.pending());
  EXPECT_FALSE(co.active());
}

TEST_F(CalloutTest, StopReturnsFalseWithoutCallingSubsystemWhenNotPending) {
  fake_callout co;

  auto r = co.stop();
  ASSERT_TRUE(r.has_value());
  EXPECT_FALSE(r.value());
  EXPECT_EQ(fake_callout_subsystem::cancel_calls, 0);
}

TEST_F(CalloutTest, DrainSucceedsImmediatelyWhenIdle) {
  fake_callout co;
  EXPECT_TRUE(co.drain().has_value());
}

TEST_F(CalloutTest, DrainCancelsPendingCallout) {
  fake_callout co;
  ASSERT_TRUE(co.reset(reloco::duration::from_millis(1), [](fake_callout &) noexcept {}).has_value());

  EXPECT_TRUE(co.drain().has_value());
  EXPECT_EQ(fake_callout_subsystem::cancel_calls, 1);
  EXPECT_FALSE(co.pending());
}

TEST_F(CalloutTest, ResetReplacesPreviousPendingCallout) {
  fake_callout co;
  ASSERT_TRUE(co.reset(reloco::duration::from_millis(1), [](fake_callout &) noexcept {}).has_value());
  EXPECT_EQ(fake_callout_subsystem::submit_calls, 1);

  ASSERT_TRUE(co.reset(reloco::duration::from_millis(2), [](fake_callout &) noexcept {}).has_value());
  EXPECT_EQ(fake_callout_subsystem::cancel_calls, 1);
  EXPECT_EQ(fake_callout_subsystem::submit_calls, 2);

  ASSERT_TRUE(co.drain().has_value());
}

TEST_F(CalloutTest, ResetPeriodicReArmsItselfAfterEachFire) {
  std::atomic<int> fire_count{0};
  fake_callout co;

  ASSERT_TRUE(co.reset_periodic(reloco::duration::from_millis(5), [&fire_count](fake_callout &) noexcept {
                  ++fire_count;
                }).has_value());

  fire(co);
  EXPECT_EQ(fire_count, 1);
  EXPECT_TRUE(co.pending()); // re-armed itself
  EXPECT_EQ(fake_callout_subsystem::submit_calls, 2);

  fire(co);
  EXPECT_EQ(fire_count, 2);
  EXPECT_TRUE(co.pending());

  ASSERT_TRUE(co.drain().has_value());
}

TEST_F(CalloutTest, ResetPeriodicStopsReArmingAfterCallbackDeactivates) {
  std::atomic<int> fire_count{0};
  fake_callout co;

  ASSERT_TRUE(co.reset_periodic(reloco::duration::from_millis(5), [&fire_count](fake_callout &self) noexcept {
                  ++fire_count;
                  if (fire_count == 2)
                    self.deactivate();
                }).has_value());

  fire(co); // fire 1: re-arms
  EXPECT_TRUE(co.pending());
  fire(co); // fire 2: calls deactivate(), then re-arm is skipped
  EXPECT_EQ(fire_count, 2);
  EXPECT_FALSE(co.pending());
  EXPECT_FALSE(co.active());
}

TEST_F(CalloutTest, DestructorCancelsAPendingCallout) {
  RELOCO_UNSAFE("only this thread uses the pending callout, which outlives its fire") {
    // A pinned link unlinks itself as it goes (Rust's Drop of a tokio timer entry): the subsystem lets go of it.
    {
      fake_callout co;
      ASSERT_TRUE(co.reset(reloco::duration::from_millis(1), [](fake_callout &) noexcept {}).has_value());
      ASSERT_NE(fake_callout_subsystem::pending_obj.get(), nullptr);
    }
    EXPECT_EQ(fake_callout_subsystem::cancel_calls, 1);
    EXPECT_EQ(fake_callout_subsystem::pending_obj.get(), nullptr);
  }
}

} // namespace
