// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// bare_metal_platform on a simulated CPU: an interrupt mask, interrupts that stay pending while masked, a
// wait-for-interrupt that sleeps until one is pending, and (in one variant) a one-shot wakeup timer.

#include <structo/io/bare_metal_platform.hpp>

#include <gtest/gtest.h>

#include <reloco/inplace_function.hpp>

#include <vector>

namespace {

using reloco::duration;
using reloco::instant;
using reloco::io::interest;
using reloco::io::io_events;

const io_events readable = io_events::readable();

std::size_t ran(reloco::result<std::size_t> r) {
  EXPECT_TRUE(r.has_value());
  return r.has_value() ? r.value() : 0U;
}

// The simulated CPU. Interrupt handlers raised while masked wait until the mask is lifted, as on real hardware.
struct cpu {
  using handler = reloco::inplace_function<void(), 4 * sizeof(void *)>;

  static inline instant clock = instant() + duration::from_secs(100);
  static inline bool masked = false;
  static inline std::vector<handler> pending{};
  static inline handler on_idle{};   // the sleep had nothing to wake it: the test raises something here
  static inline instant wakeup_at{}; // armed wakeup timer
  static inline bool wakeup_armed = false;
  static inline int sleeps = 0; // wait_for_interrupt calls that found nothing pending
  static inline int arms = 0;
  static inline duration tick{}; // for the variant without a wakeup timer: a periodic interrupt

  static void reset() {
    clock = instant() + duration::from_secs(100);
    masked = false;
    pending.clear();
    on_idle = {};
    wakeup_armed = false;
    sleeps = 0;
    arms = 0;
    tick = duration();
  }

  // An interrupt: its handler runs now, or once the mask is lifted.
  template <typename F> static void raise(F &&f) {
    if (masked) {
      pending.emplace_back(std::forward<F>(f));
    } else {
      f();
    }
  }

  static void run_pending() {
    while (!pending.empty() && !masked) {
      handler h = std::move(pending.front());
      pending.erase(pending.begin());
      h();
    }
  }
};

// OS traits with a wakeup timer.
struct timer_os {
  using irq_flags = bool;
  static instant now() noexcept { return cpu::clock; }
  static irq_flags save_irqs() noexcept { return std::exchange(cpu::masked, true); }
  static void restore_irqs(irq_flags was) noexcept {
    cpu::masked = was;
    cpu::run_pending();
  }
  static void wait_for_interrupt() noexcept {
    EXPECT_TRUE(cpu::masked); // the platform checks and sleeps with interrupts masked
    if (!cpu::pending.empty()) {
      return; // an interrupt is pending: no sleep
    }
    ++cpu::sleeps;
    if (cpu::on_idle) {
      cpu::on_idle();
      if (!cpu::pending.empty()) {
        return;
      }
    }
    if (cpu::wakeup_armed) {
      cpu::clock = cpu::wakeup_at > cpu::clock ? cpu::wakeup_at : cpu::clock;
      cpu::raise([]() noexcept {}); // the timer's interrupt
    }
  }
  static void arm_wakeup(instant at) noexcept {
    cpu::wakeup_at = at;
    cpu::wakeup_armed = true;
    ++cpu::arms;
  }
  static void disarm_wakeup() noexcept { cpu::wakeup_armed = false; }
};

// OS traits without one: a periodic tick wakes every sleep.
struct tick_os {
  using irq_flags = bool;
  static instant now() noexcept { return cpu::clock; }
  static irq_flags save_irqs() noexcept { return timer_os::save_irqs(); }
  static void restore_irqs(irq_flags was) noexcept { timer_os::restore_irqs(was); }
  static void wait_for_interrupt() noexcept {
    EXPECT_TRUE(cpu::masked);
    if (!cpu::pending.empty()) {
      return;
    }
    ++cpu::sleeps;
    if (cpu::on_idle) {
      cpu::on_idle();
      if (!cpu::pending.empty()) {
        return;
      }
    }
    cpu::clock = cpu::clock + cpu::tick;
    cpu::raise([]() noexcept {}); // the tick
  }
};

using timer_platform = structo::io::bare_metal_platform<timer_os>;
using tick_platform = structo::io::bare_metal_platform<tick_os>;
using reactor = reloco::io::basic_reactor<timer_platform>;
using tick_reactor = reloco::io::basic_reactor<tick_platform>;
static_assert(timer_platform::has_wakeup_timer, "timer_os gives a wakeup timer");
static_assert(!tick_platform::has_wakeup_timer, "tick_os does not");

class BareMetalPlatformTest : public ::testing::Test {
protected:
  void SetUp() override {
    cpu::reset();
    ASSERT_TRUE(r.open());
  }
  void TearDown() override { cpu::reset(); }
  reactor r;
};

} // namespace

TEST_F(BareMetalPlatformTest, AnInterruptWakesTheSleepingLoop) {
  structo::io::irq_source<timer_os> rx;
  int runs = 0;
  reactor::watch w;
  w.on_ready([&rx, &runs, &w](io_events ev) noexcept {
    EXPECT_TRUE(ev.any_of(readable));
    ++runs;
    rx.clear(readable); // drained
    w.cancel();
  });
  ASSERT_TRUE(w.arm(r, &rx, interest::readable()));
  cpu::on_idle = [&rx]() noexcept {
    cpu::raise([&rx]() noexcept { rx.set(readable); }); // the UART's receive interrupt
  };
  EXPECT_EQ(ran(r.run()), 1U); // slept, woke for the interrupt, ran the callback, out of work
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(cpu::sleeps, 1);
  EXPECT_FALSE(cpu::masked);
}

TEST_F(BareMetalPlatformTest, AnInterruptBeforeTheSleepIsNotLost) {
  structo::io::irq_source<timer_os> rx;
  int runs = 0;
  reactor::watch w;
  w.on_ready([&rx, &runs, &w](io_events) noexcept {
    ++runs;
    rx.clear(readable);
    w.cancel();
  });
  ASSERT_TRUE(w.arm(r, &rx, interest::readable()));
  // The interrupt fires while the platform has the mask up, after its check of pending work: it stays pending,
  // so wait_for_interrupt returns at once and the handler runs when the mask comes down.
  const bool was = timer_os::save_irqs();
  cpu::raise([&rx]() noexcept { rx.set(readable); });
  EXPECT_EQ(cpu::pending.size(), 1U);
  timer_os::restore_irqs(was);
  EXPECT_EQ(ran(r.run()), 1U);
  EXPECT_EQ(cpu::sleeps, 0); // never slept
  EXPECT_EQ(runs, 1);
}

TEST_F(BareMetalPlatformTest, TimersArmTheWakeupTimerForTheirDeadline) {
  int fired = 0;
  reactor::timer t;
  t.on_expiry([&fired]() noexcept { ++fired; });
  const instant start = cpu::clock;
  t.start_after(r, duration::from_millis(250));
  EXPECT_EQ(ran(r.run()), 1U);
  EXPECT_EQ(fired, 1);
  EXPECT_EQ(cpu::arms, 1);
  EXPECT_EQ(cpu::wakeup_at, start + duration::from_millis(250));
  EXPECT_FALSE(cpu::wakeup_armed); // disarmed after the sleep
  EXPECT_GE(cpu::clock - start, duration::from_millis(250));
}

TEST_F(BareMetalPlatformTest, PostFromAnInterruptRunsACompletion) {
  int ran_completion = 0;
  reactor::completion c(r);
  c.on_run([&ran_completion]() noexcept { ++ran_completion; });
  reactor::timer keep_alive; // work to keep run() going until the completion has run
  keep_alive.on_expiry([]() noexcept {});
  keep_alive.start_after(r, duration::from_secs(60));
  cpu::on_idle = [&c]() noexcept {
    cpu::raise([&c]() noexcept { (void)c.post(); });
    cpu::on_idle = {};
  };
  ASSERT_EQ(ran(r.run_one()), 1U);
  EXPECT_EQ(ran_completion, 1);
  keep_alive.cancel();
}

TEST_F(BareMetalPlatformTest, LevelReadinessIsReportedUntilCleared) {
  structo::io::irq_source<timer_os> rx;
  rx.set(readable); // ready before the watch exists
  int runs = 0;
  reactor::watch w;
  w.on_ready([&runs](io_events) noexcept { ++runs; });
  ASSERT_TRUE(w.arm(r, &rx, interest::readable()));
  EXPECT_EQ(ran(r.poll()), 1U); // reported at once
  EXPECT_EQ(ran(r.poll()), 1U); // still ready: reported again after the callback
  rx.clear(readable);
  EXPECT_EQ(ran(r.poll()), 1U); // the repoll queued before the clear runs once...
  EXPECT_EQ(ran(r.poll()), 0U); // ...then nothing
  rx.pulse(readable);           // a one-off event
  EXPECT_EQ(ran(r.poll()), 1U);
  w.cancel();
  rx.set(readable);
  EXPECT_EQ(ran(r.poll()), 0U); // unhooked
  EXPECT_EQ(runs, 4);
}

TEST(BareMetalPlatformTickTest, WithoutAWakeupTimerTheTickWakesTheLoop) {
  cpu::reset();
  cpu::tick = duration::from_millis(10);
  tick_reactor r;
  ASSERT_TRUE(r.open());
  int fired = 0;
  tick_reactor::timer t;
  t.on_expiry([&fired]() noexcept { ++fired; });
  const instant start = cpu::clock;
  t.start_after(r, duration::from_millis(35));
  EXPECT_EQ(ran(r.run()), 1U);
  EXPECT_EQ(fired, 1);
  EXPECT_EQ(cpu::sleeps, 4); // ticks at 10, 20, 30, 40 ms: the timer fires at the first one after it is due
  EXPECT_EQ(cpu::clock - start, duration::from_millis(40));
  cpu::reset();
}
