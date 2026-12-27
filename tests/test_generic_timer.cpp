// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

// The ARM generic timer driver against a model of a timer's registers (ISTATUS follows the count and the compare
// value, as in hardware): timer_ref one-shot/periodic/polled, the interrupt handler, context save/restore, the
// counter as a time source and clock, and the controls each exception level has (CNTFRQ, SCR_EL3.ST, CNTHCTL in
// both E2H layouts, CNTVOFF, CNTKCTL), with what a level below them gets. examples/baremetal_qemu_virt_generic_timer
// runs the native register policies at EL3, Secure EL1, EL2 and EL1 on QEMU.

#include <gtest/gtest.h>

#include "test_cell.hpp"
#include "test_global.hpp"

#include <structo/arch/arm/generic_timer.hpp>
#include <structo/hw/clock_ref.hpp>
#include <structo/hw/time_source_ref.hpp>
#include <structo/hw/timer_ref.hpp>

#include <reloco/array.hpp>

#include <atomic>
#include <cstdint>

namespace {

namespace arm = structo::arch::arm;
using arm::generic_timer_kind;
using structo::hw::timer_mode;
using structo::hw::timer_ref;
namespace ctl = arm::generic_timer_ctl;

constexpr std::uint64_t hz = 62'500'000; // QEMU's default CNTFRQ: 62 500 ticks per millisecond.

struct timer_state {
  std::uint64_t frequency = hz;
  std::uint64_t count = 0;
  std::uint32_t control = ctl::enable; // Left enabled by whoever ran before.
  std::uint64_t compare = 0;
  bool accessible = true;
  /** 'c' for each write of the compare value, 'C' of the control. */
  reloco::array<char, 32> writes{};
  std::size_t write_count = 0;
  std::uint64_t tick_on_read = 0;

  void log(char c) {
    if (write_count < writes.size())
      writes[write_count++] = c;
  }
};
const test_global<timer_state> state;

template <generic_timer_kind Kind> struct fake_regs {
  static constexpr generic_timer_kind kind = Kind;
  bool accessible() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return state.get().accessible; }
  }
  std::uint64_t frequency() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return state.get().frequency; }
  }
  std::uint64_t count() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      const std::uint64_t c = state.get().count;
      state.get().count += state.get().tick_on_read;
      return c;
    }
  }
  std::uint32_t ctl() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      state.get().count += state.get().tick_on_read; // A counter that runs while software polls.
      const bool due = (state.get().control & ctl::enable) != 0 && state.get().count >= state.get().compare;
      return state.get().control | (due ? ctl::istatus : 0u);
    }
  }
  void set_ctl(std::uint32_t v) const {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      state.get().control = v & (ctl::enable | ctl::imask);
      state.get().log('C');
    }
  }
  std::uint64_t cval() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return state.get().compare; }
  }
  void set_cval(std::uint64_t v) const {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      state.get().compare = v;
      state.get().log('c');
    }
  }
};
/** The timer's output: what the interrupt controller sees. */
bool asserted() {
  return (fake_regs<generic_timer_kind::el1_virtual>{}.ctl() & (ctl::istatus | ctl::imask)) == ctl::istatus;
}

using vtimer_t = arm::generic_timer<fake_regs<generic_timer_kind::el1_virtual>>;

std::atomic<int> callbacks{0};
void on_expiry() { ++callbacks; }

template <typename R> auto ok(const R &r) {
  EXPECT_TRUE(r);
  return *r;
}

struct GenericTimerTest : ::testing::Test {
  const test_cell<vtimer_t> timer{};
  void SetUp() override {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      state.get() = timer_state{};
      callbacks = 0;
    }
  }
  void init() { ASSERT_TRUE(timer->try_init()); }
};

TEST_F(GenericTimerTest, InitDisablesTheTimerAndNeedsAccessAndAFrequency) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    EXPECT_EQ(timer->cancel().error(), reloco::error::invalid_state);
    state.get().accessible = false;
    EXPECT_EQ(timer->try_init().error(), reloco::error::permission_denied);
    state.get().accessible = true;
    state.get().frequency = 0;
    EXPECT_EQ(timer->try_init().error(), reloco::error::invalid_state);
    ASSERT_TRUE(timer->try_init({24'000'000, 0}));
    EXPECT_EQ(timer->frequency_hz(), 24'000'000u);
    EXPECT_EQ(state.get().control, 0u);
    EXPECT_EQ(timer->interrupt(), 27u);
    ASSERT_TRUE(timer->try_init({1, 99}));
    EXPECT_EQ(timer->interrupt(), 99u);
    EXPECT_EQ(vtimer_t::interrupt_config().trigger, structo::hw::irq_trigger::level);
  }
}

TEST_F(GenericTimerTest, EachTimerHasItsServerBaseSystemArchitecturePpi) {
  EXPECT_EQ(arm::default_ppi(generic_timer_kind::el1_physical), 30u);
  EXPECT_EQ(arm::default_ppi(generic_timer_kind::el1_virtual), 27u);
  EXPECT_EQ(arm::default_ppi(generic_timer_kind::el2_physical), 26u);
  EXPECT_EQ(arm::default_ppi(generic_timer_kind::el2_virtual), 28u);
  EXPECT_EQ(arm::default_ppi(generic_timer_kind::secure_el1_physical), 29u);
  EXPECT_EQ(arm::default_ppi(generic_timer_kind::secure_el2_physical), 20u);
  EXPECT_EQ(arm::default_ppi(generic_timer_kind::secure_el2_virtual), 19u);
}

TEST_F(GenericTimerTest, OneShotSetsTheCompareValueBeforeEnablingAndStopsAfterFiring) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    timer_ref t(*timer);
    ASSERT_TRUE(t.set_callback(on_expiry));
    state.get().count = 1000;
    state.get().write_count = 0;
    ASSERT_TRUE(t.start(reloco::duration::from_millis(2)));
    EXPECT_EQ(state.get().compare, 1000u + 125'000u);
    EXPECT_EQ(state.get().control, ctl::enable);
    ASSERT_GE(state.get().write_count, 3u); // disable, compare, enable
    EXPECT_EQ(state.get().writes[state.get().write_count - 2], 'c');
    EXPECT_EQ(state.get().writes[state.get().write_count - 1], 'C');
    EXPECT_FALSE(asserted());
    EXPECT_FALSE(timer->handle_interrupt());

    state.get().count = 126'000;
    EXPECT_TRUE(asserted());
    EXPECT_TRUE(timer->handle_interrupt());
    EXPECT_FALSE(asserted()); // Disabled: the PPI drops before EOI.
    EXPECT_EQ(callbacks, 1);
    EXPECT_FALSE(ok(t.is_active()));
    EXPECT_TRUE(t.try_wait());
    EXPECT_EQ(t.try_wait().error(), reloco::error::try_again);
  }
}

TEST_F(GenericTimerTest, PeriodicRearmsFromTheDeadlineAndSkipsMissedPeriods) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    timer_ref t(*timer);
    ASSERT_TRUE(t.set_callback(on_expiry));
    ASSERT_TRUE(t.start_periodic(reloco::duration::from_millis(1)));
    EXPECT_EQ(state.get().compare, 62'500u);
    state.get().count = 63'000;
    EXPECT_TRUE(timer->handle_interrupt());
    EXPECT_EQ(state.get().compare, 125'000u);
    EXPECT_FALSE(asserted());
    state.get().count = 400'000; // Missed several periods.
    EXPECT_TRUE(timer->handle_interrupt());
    EXPECT_EQ(state.get().compare, 462'500u);
    EXPECT_EQ(callbacks, 2);
    ASSERT_TRUE(t.cancel());
    EXPECT_EQ(state.get().control, 0u);
  }
}

TEST_F(GenericTimerTest, PolledTimerMasksItsOutputAndWaitSeesTheExpiry) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    timer_ref t(*timer);
    ASSERT_TRUE(t.set_callback(on_expiry));
    ASSERT_TRUE(timer->set_polled(true));
    ASSERT_TRUE(t.start(reloco::duration::from_micros(16))); // 1000 ticks
    EXPECT_EQ(state.get().control, ctl::enable | ctl::imask);
    EXPECT_EQ(t.try_wait().error(), reloco::error::try_again);
    state.get().count = 1000;
    EXPECT_FALSE(asserted()); // IMASK: nothing reaches the interrupt controller.
    EXPECT_TRUE(t.try_wait());
    EXPECT_EQ(callbacks, 1);
    state.get().tick_on_read = 200;
    ASSERT_TRUE(t.start(reloco::duration::from_micros(16)));
    EXPECT_TRUE(t.wait());
    EXPECT_EQ(callbacks, 2);
    ASSERT_TRUE(timer->set_polled(false));
  }
}

TEST_F(GenericTimerTest, ATimerNotArmedThroughTheDriverIsDisabledByTheHandler) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    state.get().control = ctl::enable; // Someone else enabled it, due at once.
    state.get().compare = 0;
    EXPECT_TRUE(asserted());
    EXPECT_FALSE(timer->handle_interrupt());
    EXPECT_FALSE(asserted());
  }
}

TEST_F(GenericTimerTest, RemainingCapabilitiesAndBadPeriods) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    timer_ref t(*timer);
    EXPECT_EQ(t.remaining().error(), reloco::error::invalid_state);
    ASSERT_TRUE(t.start(reloco::duration::from_millis(4)));
    state.get().count = 125'000;
    EXPECT_EQ(ok(t.remaining()), reloco::duration::from_millis(2));
    EXPECT_EQ(t.start(reloco::duration{}).error(), reloco::error::invalid_argument);
    const auto caps = ok(t.capabilities());
    EXPECT_TRUE(caps.is_per_cpu);
    EXPECT_TRUE(caps.supports_callback);
    EXPECT_EQ(caps.clock_hz, hz);
    EXPECT_EQ(caps.resolution, reloco::duration::from_nanos(16));
  }
}

TEST_F(GenericTimerTest, ContextRestoresTheCompareValueBeforeTheControl) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    timer_ref t(*timer);
    ASSERT_TRUE(t.set_callback(on_expiry));
    ASSERT_TRUE(t.start(reloco::duration::from_millis(1)));
    reloco::array<std::uint32_t, vtimer_t::context_words()> ctx{};
    ASSERT_TRUE(timer->save(ctx));
    ASSERT_TRUE(timer->try_disable());
    state.get().count = 100'000; // Due while the CPU was off...
    EXPECT_FALSE(asserted());
    state.get().compare = 7;
    state.get().write_count = 0;
    ASSERT_TRUE(timer->restore(ctx));
    EXPECT_EQ(state.get().compare, 62'500u);
    EXPECT_EQ(state.get().writes[state.get().write_count - 2], 'c');
    EXPECT_EQ(state.get().writes[state.get().write_count - 1], 'C');
    EXPECT_TRUE(asserted()); // ... so it fires at once.
    EXPECT_TRUE(timer->handle_interrupt());
    EXPECT_EQ(callbacks, 1);
    EXPECT_EQ(timer->save(reloco::span<std::uint32_t>(ctx).first(2)).error(), reloco::error::capacity_exceeded);
  }
}

struct fake_counter {
  bool accessible() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return state.get().accessible; }
  }
  std::uint64_t frequency() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return state.get().frequency; }
  }
  std::uint64_t count() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return state.get().count; }
  }
};

TEST_F(GenericTimerTest, TheCounterAsTimeSourceAndClock) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    arm::generic_counter<fake_counter> counter;
    state.get().accessible = false;
    EXPECT_EQ(counter.try_init().error(), reloco::error::permission_denied);
    state.get().accessible = true;
    ASSERT_TRUE(counter.try_init());
    state.get().count = 987'654;
    structo::hw::time_source_ref source(counter);
    EXPECT_EQ(ok(source.try_now()).raw(), 987'654u);
    EXPECT_EQ(ok(source.capabilities()).clock_hz, hz);
    structo::hw::clock_ref clock(counter);
    EXPECT_EQ(ok(clock.read()).raw(), 987'654u);
    EXPECT_EQ(ok(clock.to_duration(structo::hw::cycles{62'500})), reloco::duration::from_millis(1));
  }
}

// ============================================================================
// Controls
// ============================================================================

struct control_state {
  unsigned level = 3;
  std::uint64_t cntfrq = hz;
  std::uint64_t scr = 0x501;
  std::uint64_t cnthctl = 0;
  bool e2h = false;
  std::uint64_t cntvoff = 0;
  std::uint64_t cntkctl = 0;
};
control_state cs;

template <bool HasSt> struct fake_control_regs {
  static constexpr bool has_secure_el1_control = HasSt;
  unsigned level() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return cs.level; }
  }
  std::uint64_t cntfrq() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return cs.cntfrq; }
  }
  void set_cntfrq(std::uint64_t v) const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { cs.cntfrq = v; }
  }
  std::uint64_t scr() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return cs.scr; }
  }
  void set_scr(std::uint64_t v) const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { cs.scr = v; }
  }
  std::uint64_t cnthctl() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return cs.cnthctl; }
  }
  void set_cnthctl(std::uint64_t v) const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { cs.cnthctl = v; }
  }
  bool e2h() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return cs.e2h; }
  }
  std::uint64_t cntvoff() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return cs.cntvoff; }
  }
  void set_cntvoff(std::uint64_t v) const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { cs.cntvoff = v; }
  }
  std::uint64_t cntkctl() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return cs.cntkctl; }
  }
  void set_cntkctl(std::uint64_t v) const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { cs.cntkctl = v; }
  }
};

struct GenericTimerControlTest : ::testing::Test {
  arm::generic_timer_control<fake_control_regs<true>> control;
  void SetUp() override {
    RELOCO_UNSAFE("only this thread uses the mock registers") { cs = control_state{}; }
  }
};

TEST_F(GenericTimerControlTest, El3SetsTheFrequencyAndSecureEl1Access) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    ASSERT_TRUE(control.set_frequency(24'000'000));
    EXPECT_EQ(control.frequency(), 24'000'000u);
    EXPECT_EQ(control.set_frequency(0).error(), reloco::error::invalid_argument);
    ASSERT_TRUE(control.set_secure_el1_access(true));
    EXPECT_EQ(cs.scr, 0x501u | (1u << 11)); // ST, the rest of SCR_EL3 untouched
    EXPECT_TRUE(ok(control.secure_el1_access()));
    ASSERT_TRUE(control.set_secure_el1_access(false));
    EXPECT_EQ(cs.scr, 0x501u);
    cs.level = 2;
    EXPECT_EQ(control.set_secure_el1_access(true).error(), reloco::error::permission_denied);
    arm::generic_timer_control<fake_control_regs<false>> aarch32;
    cs.level = 3;
    EXPECT_EQ(aarch32.set_secure_el1_access(true).error(), reloco::error::unsupported_operation);
  }
}

TEST_F(GenericTimerControlTest, El2GrantsEl1PhysicalAccessInEitherE2hLayout) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    cs.level = 2;
    cs.cnthctl = 0x30; // Other bits (event stream) kept.
    ASSERT_TRUE(control.set_el1_access({true, false}));
    EXPECT_EQ(cs.cnthctl, 0x31u);
    ASSERT_TRUE(control.set_el1_access({true, true}));
    EXPECT_EQ(cs.cnthctl, 0x33u);
    const auto a = ok(control.el1_access());
    EXPECT_TRUE(a.physical_counter);
    EXPECT_TRUE(a.physical_timer);
    cs.e2h = true;
    cs.cnthctl = 0;
    ASSERT_TRUE(control.set_el1_access({true, true}));
    EXPECT_EQ(cs.cnthctl, (1u << 10) | (1u << 11));
    ASSERT_TRUE(control.set_el1_access({false, false}));
    EXPECT_EQ(cs.cnthctl, 0u);

    ASSERT_TRUE(control.set_virtual_offset(0x1234));
    EXPECT_EQ(ok(control.virtual_offset()), 0x1234u);
    cs.level = 1;
    EXPECT_EQ(control.set_el1_access({}).error(), reloco::error::permission_denied);
    EXPECT_EQ(control.set_virtual_offset(1).error(), reloco::error::permission_denied);
    cs.level = 0; // Unknown (an AArch32 PL1 mode): left to the hardware.
    EXPECT_TRUE(control.set_virtual_offset(1));
  }
}

TEST_F(GenericTimerControlTest, El1SetsWhatEl0MayUse) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    cs.level = 1;
    cs.cntkctl = 0xF0; // Event stream bits kept.
    ASSERT_TRUE(control.set_el0_access({true, true, false, true}));
    EXPECT_EQ(cs.cntkctl, 0xF0u | 0x1u | 0x2u | (1u << 8));
    const auto a = ok(control.el0_access());
    EXPECT_TRUE(a.physical_counter);
    EXPECT_TRUE(a.virtual_counter);
    EXPECT_FALSE(a.physical_timer);
    EXPECT_TRUE(a.virtual_timer);
  }
}

} // namespace
