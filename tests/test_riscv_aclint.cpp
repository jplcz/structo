// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

// The RISC-V ACLINT/CLINT drivers against a model of the hardware: the MTIMER as a timer_ref / time_source_ref /
// clock_ref backend (one-shot, periodic, polled, per-hart compares, the 32-bit compare write sequence,
// suspend/hotplug), and the MSWI/SSWI as an irqc_ref IPI controller (identities multiplexed on one software
// interrupt, masking, deferral, hart contexts). examples/baremetal_qemu_virt_riscv_irq runs them on QEMU.

#include <gtest/gtest.h>

#include "test_cell.hpp"
#include "test_global.hpp"

#include <reloco/lifetime.hpp>
#include <structo/arch/riscv/aclint.hpp>
#include <structo/arch/riscv/clint.hpp>
#include <structo/hw/clock_ref.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/hw/time_source_ref.hpp>
#include <structo/hw/timer_ref.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/array.hpp>

#include <atomic>
#include <cstdint>

namespace {

namespace riscv = structo::arch::riscv;
namespace irq = structo::arch::riscv::irq;
using structo::hw::irq_config;
using structo::hw::irq_map_data;
using structo::hw::irq_polarity;
using structo::hw::irq_security_domain;
using structo::hw::irq_source;
using structo::hw::irq_trigger;
using structo::hw::irqc_ref;
using structo::hw::timer_mode;
using structo::hw::timer_ref;

constexpr irq_config edge{irq_trigger::edge, irq_polarity::active_high};
constexpr irq_config level{irq_trigger::level, irq_polarity::active_high};
constexpr std::uint64_t never = ~std::uint64_t{0};
constexpr std::uint64_t hz = 10'000'000; // QEMU virt's timebase: 10 000 ticks per millisecond.

std::atomic<std::uint32_t> current_hart{0};
struct test_hart {
  static std::uint32_t current() noexcept { return current_hart; }
};
struct no_sync {
  static void before_ipi() noexcept {}
  static void after_csr() noexcept {}
};

/** A CLINT-layout ACLINT: MSWI at 0, MTIMER compares at 0x4000, mtime at 0xBFF8; an SSWI at 0x1'0000. Four hart
 * indices. */
struct fake_aclint {
  static constexpr std::uint64_t sswi = 0x1'0000;
  static constexpr std::uint32_t harts = 4;

  std::uint64_t mtime = 0;
  reloco::array<std::uint64_t, harts> mtimecmp{};
  reloco::array<std::uint32_t, harts> msip{};
  reloco::array<bool, harts> ssip{};
  /** Each 32-bit write to a compare register: (index << 40) | (half << 32) | value. */
  reloco::array<std::uint64_t, 64> compare_writes{};
  std::size_t compare_write_count = 0;
  std::uint32_t raises = 0;
  /** mtime advances by this much on each read of its high half (a counter running while it is read). */
  std::uint64_t tick_on_read = 0;

  [[nodiscard]] bool mtip(std::uint32_t i) const { return mtime >= mtimecmp[i]; }

  std::uint32_t read32(std::uint64_t a) {
    if (a < 4 * harts)
      return msip[a / 4];
    if (a >= 0x4000 && a < 0x4000 + 8 * harts) {
      const std::uint64_t v = mtimecmp[(a - 0x4000) / 8];
      return static_cast<std::uint32_t>((a & 4) != 0 ? v >> 32 : v);
    }
    if (a == 0xBFF8)
      return static_cast<std::uint32_t>(mtime);
    if (a == 0xBFFC) {
      const std::uint32_t hi = static_cast<std::uint32_t>(mtime >> 32);
      mtime += tick_on_read;
      return hi;
    }
    return 0; // setssip reads as zero.
  }
  void write32(std::uint64_t a, std::uint32_t v) {
    if (a < 4 * harts) {
      msip[a / 4] = v & 1u;
      raises += v & 1u;
    } else if (a >= 0x4000 && a < 0x4000 + 8 * harts) {
      const std::uint64_t i = (a - 0x4000) / 8;
      const bool high = (a & 4) != 0;
      std::uint64_t &r = mtimecmp[i];
      r = high ? (r & 0xFFFF'FFFFu) | (std::uint64_t{v} << 32) : (r & ~std::uint64_t{0xFFFF'FFFFu}) | v;
      if (compare_write_count < compare_writes.size())
        compare_writes[compare_write_count++] = (i << 40) | (std::uint64_t{high} << 32) | v;
    } else if (a == 0xBFF8) {
      mtime = (mtime & ~std::uint64_t{0xFFFF'FFFFu}) | v;
    } else if (a == 0xBFFC) {
      mtime = (mtime & 0xFFFF'FFFFu) | (std::uint64_t{v} << 32);
    } else if (a >= sswi && a < sswi + 4 * harts) {
      if ((v & 1u) != 0) {
        ssip[(a - sswi) / 4] = true;
        ++raises;
      }
    }
  }
};

/** The SSWI's sip.SSIP of the calling (test) hart. */
struct fake_sip {
  fake_aclint *dev = nullptr;
  std::uint32_t index_of_current() const { return current_hart == 3 ? 1 : 0; } // harts {0, 3}
  void clear_ssip() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { dev->ssip[index_of_current()] = false; }
  }
  [[nodiscard]] bool ssip_pending() const {
    RELOCO_UNSAFE("only this thread uses the mock registers") { return dev->ssip[index_of_current()]; }
  }
};

template <typename Fake> struct fake_space_traits {
  static reloco::result<std::uint8_t> read8(Fake &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<std::uint16_t> read16(Fake &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<std::uint32_t> read32(Fake &f, std::uint64_t a) noexcept { return f.read32(a); }
  static reloco::result<std::uint64_t> read64(Fake &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> write8(Fake &, std::uint64_t, std::uint8_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> write16(Fake &, std::uint64_t, std::uint16_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> write32(Fake &f, std::uint64_t a, std::uint32_t v) noexcept {
    f.write32(a, v);
    return {};
  }
  static reloco::result<void> write64(Fake &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
};

} // namespace

template <> struct structo::io_space_traits<fake_aclint> : fake_space_traits<fake_aclint> {};

namespace {

using mtimer_t = riscv::aclint_mtimer<test_hart>;
using mswi_t = riscv::aclint_mswi<no_sync, test_hart>;
using sswi_t = riscv::aclint_sswi<no_sync, test_hart, fake_sip>;

const reloco::array<std::uint32_t, 2> two_harts = {0, 3}; // Hart IDs of indices 0 and 1.

/** The value of a successful result (reloco has no `*` on a temporary one). */
template <typename R> auto ok(const R &r) {
  EXPECT_TRUE(r);
  return *r;
}

std::atomic<int> callbacks{0};
void on_expiry() { ++callbacks; }

struct AclintTest : ::testing::Test {
  const test_cell<fake_aclint> dev{};
  structo::io_space_ref<structo::device_io_space> regs{*dev};

  void SetUp() override {
    current_hart = 0;
    callbacks = 0;
    for (std::uint64_t &c : dev->mtimecmp)
      c = 12345; // Whatever firmware left.
  }
};

// ============================================================================
// MTIMER
// ============================================================================

struct MtimerTest : AclintTest {
  const test_cell<mtimer_t> timer{regs, riscv::aclint_mtimer_layout::clint(0)};
  const test_cell<reloco::array<riscv::aclint_timer_slot, 2>> slots{};

  void init() { ASSERT_TRUE(timer->try_init({hz}, {two_harts, *slots})); }
};

TEST_F(MtimerTest, InitValidatesItsStorageAndDisarmsEveryHart) {
  EXPECT_EQ(timer->try_init({0}, {two_harts, *slots}).error(), reloco::error::invalid_argument);
  EXPECT_EQ(timer->try_init({hz}, {{}, *slots}).error(), reloco::error::invalid_argument);
  EXPECT_EQ(timer->try_init({hz}, {two_harts, reloco::span<riscv::aclint_timer_slot>(*slots).first(1)}).error(),
            reloco::error::capacity_exceeded);
  EXPECT_EQ(timer->cancel().error(), reloco::error::invalid_state);
  init();
  EXPECT_EQ(dev->mtimecmp[0], never);
  EXPECT_EQ(dev->mtimecmp[1], never);
  EXPECT_EQ(dev->mtimecmp[2], 12345u); // Not this device's hart.
  EXPECT_EQ(riscv::aclint_mtimer_layout::aclint(0x4000).mtime, 0xBFF8u);
}

TEST_F(MtimerTest, ReadsMtimeAsTwoHalvesEvenWhenTheLowHalfWraps) {
  init();
  dev->mtime = 0x1'FFFF'FFF0;
  auto t = timer->now();
  ASSERT_TRUE(t);
  EXPECT_EQ(*t, 0x1'FFFF'FFF0u);
  // The counter carries into the high half between the two reads of it: read again.
  dev->mtime = 0x1'FFFF'FFF0;
  dev->tick_on_read = 0x20;
  t = timer->now();
  ASSERT_TRUE(t);
  EXPECT_GE(*t, 0x2'0000'0000u);
  dev->tick_on_read = 0;
  ASSERT_TRUE(timer->set_time(0x5'0000'0007));
  EXPECT_EQ(dev->mtime, 0x5'0000'0007u);
}

TEST_F(MtimerTest, CompareRegistersAreWrittenInTheSpecSequence) {
  init();
  dev->compare_write_count = 0;
  ASSERT_TRUE(timer->set_compare(3, 0x0000'0002'0000'0010));
  ASSERT_EQ(dev->compare_write_count, 3u);
  EXPECT_EQ(dev->compare_writes[0], (std::uint64_t{1} << 40) | 0xFFFF'FFFFu);                    // low: all ones
  EXPECT_EQ(dev->compare_writes[1], (std::uint64_t{1} << 40) | (std::uint64_t{1} << 32) | 0x2u); // high
  EXPECT_EQ(dev->compare_writes[2], (std::uint64_t{1} << 40) | 0x10u);                           // low
  auto c = timer->compare(3);
  ASSERT_TRUE(c);
  EXPECT_EQ(*c, 0x2'0000'0010u);
  EXPECT_EQ(timer->set_compare(7, 0).error(), reloco::error::not_found);
}

TEST_F(MtimerTest, OneShotThroughTimerRefCallsBackOnceFromTheInterrupt) {
  init();
  timer_ref t(*timer);
  ASSERT_TRUE(t.set_callback(on_expiry));
  dev->mtime = 1000;
  ASSERT_TRUE(t.start(reloco::duration::from_millis(2)));
  EXPECT_EQ(dev->mtimecmp[0], 1000u + 20'000u);
  EXPECT_TRUE(ok(t.is_active()));
  EXPECT_FALSE(timer->handle_interrupt()); // Not due: someone else's interrupt.
  EXPECT_EQ(t.try_wait().error(), reloco::error::try_again);

  dev->mtime = 21'000;
  EXPECT_TRUE(dev->mtip(0));
  EXPECT_TRUE(timer->handle_interrupt());
  EXPECT_EQ(callbacks, 1);
  EXPECT_FALSE(dev->mtip(0)); // Disarmed: the interrupt stops.
  EXPECT_FALSE(ok(t.is_active()));
  EXPECT_TRUE(t.try_wait());
  EXPECT_EQ(t.try_wait().error(), reloco::error::try_again);
  EXPECT_FALSE(timer->handle_interrupt());
  EXPECT_EQ(callbacks, 1);
}

TEST_F(MtimerTest, PeriodicRearmsFromTheDeadlineAndSkipsMissedPeriods) {
  init();
  timer_ref t(*timer);
  ASSERT_TRUE(t.set_callback(on_expiry));
  ASSERT_TRUE(t.start_periodic(reloco::duration::from_millis(1)));
  EXPECT_EQ(dev->mtimecmp[0], 10'000u);
  dev->mtime = 10'300; // Taken a little late: the next deadline does not drift.
  EXPECT_TRUE(timer->handle_interrupt());
  EXPECT_EQ(dev->mtimecmp[0], 20'000u);
  dev->mtime = 55'000; // Missed three periods.
  EXPECT_TRUE(timer->handle_interrupt());
  EXPECT_EQ(dev->mtimecmp[0], 65'000u);
  EXPECT_EQ(callbacks, 2);
  EXPECT_TRUE(ok(t.is_active()));
  ASSERT_TRUE(t.cancel());
  EXPECT_EQ(dev->mtimecmp[0], never);
  EXPECT_FALSE(ok(t.is_active()));
}

TEST_F(MtimerTest, PolledExpiryWithoutTheInterrupt) {
  init();
  timer_ref t(*timer);
  ASSERT_TRUE(t.set_callback(on_expiry));
  ASSERT_TRUE(t.start(reloco::duration::from_micros(100))); // 1000 ticks
  EXPECT_EQ(t.try_wait().error(), reloco::error::try_again);
  dev->mtime = 1000;
  EXPECT_TRUE(t.try_wait());
  EXPECT_EQ(callbacks, 1);
  EXPECT_EQ(dev->mtimecmp[0], never);
  // wait() spins on try_wait: a counter that runs while it is read gets there.
  dev->tick_on_read = 100;
  ASSERT_TRUE(t.start(reloco::duration::from_micros(100)));
  EXPECT_TRUE(t.wait());
  EXPECT_EQ(callbacks, 2);
}

TEST_F(MtimerTest, RemainingCapabilitiesAndBadPeriods) {
  init();
  timer_ref t(*timer);
  EXPECT_EQ(t.remaining().error(), reloco::error::invalid_state);
  ASSERT_TRUE(t.start(reloco::duration::from_millis(5)));
  dev->mtime = 20'000;
  auto left = t.remaining();
  ASSERT_TRUE(left);
  EXPECT_EQ(*left, reloco::duration::from_millis(3));
  dev->mtime = 60'000;
  EXPECT_EQ(ok(t.remaining()), reloco::duration{});
  EXPECT_EQ(t.start(reloco::duration{}).error(), reloco::error::invalid_argument);

  auto caps = t.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_TRUE(caps->is_per_cpu);
  EXPECT_TRUE(caps->supports_callback);
  EXPECT_TRUE(caps->supports_periodic);
  EXPECT_EQ(caps->clock_hz, hz);
  EXPECT_EQ(caps->resolution, reloco::duration::from_nanos(100));
}

TEST_F(MtimerTest, EachHartHasItsOwnCompareAndSlot) {
  init();
  timer_ref t(*timer);
  current_hart = 3;
  ASSERT_TRUE(t.start(reloco::duration::from_millis(1)));
  EXPECT_EQ(dev->mtimecmp[1], 10'000u);
  EXPECT_EQ(dev->mtimecmp[0], never);
  current_hart = 0;
  EXPECT_FALSE(ok(t.is_active()));
  current_hart = 3;
  EXPECT_TRUE(ok(t.is_active()));
  current_hart = 5;
  EXPECT_EQ(t.start(reloco::duration::from_millis(1)).error(), reloco::error::not_found);
  EXPECT_FALSE(timer->handle_interrupt());
}

TEST_F(MtimerTest, AnInterruptNotArmedThroughTheDriverIsSilenced) {
  init();
  ASSERT_TRUE(timer->set_compare(0, 0)); // Raw: firmware armed it.
  EXPECT_TRUE(dev->mtip(0));
  EXPECT_FALSE(timer->handle_interrupt());
  EXPECT_FALSE(dev->mtip(0));

  // Armed, then the compare register changed under the driver: put back, not taken early.
  ASSERT_TRUE(timer->start_ticks(timer_mode::one_shot, 5000));
  ASSERT_TRUE(timer->set_compare(0, 0));
  EXPECT_TRUE(dev->mtip(0));
  EXPECT_FALSE(timer->handle_interrupt());
  EXPECT_FALSE(dev->mtip(0));
  EXPECT_EQ(dev->mtimecmp[0], 5000u);
  EXPECT_EQ(callbacks, 0);
}

TEST_F(MtimerTest, HartContextSurvivesTheHartGoingOffline) {
  init();
  timer_ref t(*timer);
  ASSERT_TRUE(t.set_callback(on_expiry));
  ASSERT_TRUE(t.start(reloco::duration::from_millis(1)));
  reloco::array<std::uint32_t, mtimer_t::hart_context_words()> ctx{};
  ASSERT_TRUE(timer->save_hart(ctx));
  ASSERT_TRUE(timer->try_disable_hart());
  dev->mtime = 50'000;
  EXPECT_FALSE(dev->mtip(0));
  ASSERT_TRUE(timer->restore_hart(ctx));
  EXPECT_TRUE(dev->mtip(0)); // The deadline passed meanwhile: it interrupts at once.
  EXPECT_TRUE(timer->handle_interrupt());
  EXPECT_EQ(callbacks, 1);
  EXPECT_EQ(timer->save_hart(reloco::span<std::uint32_t>(ctx).first(1)).error(), reloco::error::capacity_exceeded);
}

TEST_F(MtimerTest, SuspendRestoresCompareRegistersAndNeverRunsMtimeBackwards) {
  init();
  ASSERT_TRUE(timer->set_compare(0, 70'000));
  ASSERT_TRUE(timer->set_compare(3, 80'000));
  dev->mtime = 60'000;
  reloco::array<std::uint32_t, 16> ctx{};
  ASSERT_EQ(timer->context_words(), 6u);
  ASSERT_TRUE(timer->save(reloco::span<std::uint32_t>(ctx).first(timer->context_words())));
  // Power lost: the counter restarts and the compares are gone.
  dev->mtime = 5;
  dev->mtimecmp[0] = dev->mtimecmp[1] = 0;
  ASSERT_TRUE(timer->restore(reloco::span<const std::uint32_t>(ctx).first(timer->context_words())));
  EXPECT_EQ(dev->mtime, 60'000u);
  EXPECT_EQ(dev->mtimecmp[0], 70'000u);
  EXPECT_EQ(dev->mtimecmp[1], 80'000u);
  // The counter kept running through a shallow suspend: left alone.
  dev->mtime = 90'000;
  ASSERT_TRUE(timer->restore(reloco::span<const std::uint32_t>(ctx).first(timer->context_words())));
  EXPECT_EQ(dev->mtime, 90'000u);
}

TEST_F(MtimerTest, MtimeAsTimeSourceAndClock) {
  init();
  dev->mtime = 123'456;
  structo::hw::time_source_ref ts(*timer);
  auto now = ts.try_now();
  ASSERT_TRUE(now);
  EXPECT_EQ(now->raw(), 123'456u);
  auto caps = ts.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_EQ(caps->clock_hz, hz);
  EXPECT_TRUE(caps->is_monotonic);
  structo::hw::clock_ref clock(*timer);
  auto c = clock.read();
  ASSERT_TRUE(c);
  EXPECT_EQ(c->raw(), 123'456u);
  EXPECT_EQ(ok(clock.frequency_hz()), hz);
  EXPECT_EQ(ok(clock.to_duration(structo::hw::cycles{10'000})), reloco::duration::from_millis(1));
}

// ============================================================================
// MSWI / SSWI
// ============================================================================

std::atomic<int> ipi_handled{0};
const test_global<reloco::array<std::uint32_t, 8>> ipi_order;
std::atomic<bool> defer_next{false};
mswi_t *deferring = nullptr;

void on_ipi(const irq_source &src) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    if (ipi_handled < 8)
      ipi_order.get()[static_cast<std::size_t>(ipi_handled)] = src.irq();
    ++ipi_handled;
    if (defer_next && deferring != nullptr)
      deferring->defer_to_thread();
  }
}

struct RELOCO_OWNER SwiTest : AclintTest {
  const test_cell<mswi_t> swi{regs, 0u};
  const test_cell<reloco::array<irq::line, 5>> lines{};
  const test_cell<reloco::array<riscv::aclint_ipi_word, 2>> pending{};
  irqc_ref pic{*swi};

  void SetUp() override {
    RELOCO_UNSAFE("only this thread uses the mock registers") {
      AclintTest::SetUp();
      ipi_handled = 0;
      defer_next = false;
      deferring = &*swi;
    }
  }
  void init() { ASSERT_TRUE(swi->try_init({4}, {*lines, two_harts, *pending})); }
  const irq_source &setup(std::uint32_t id) RELOCO_LIFETIMEBOUND {
    auto s = pic.map_intr(irq_map_data::from_gsi(id));
    EXPECT_TRUE(s);
    EXPECT_TRUE(pic.setup_intr(*s, edge, on_ipi));
    return *s;
  }
  std::uint64_t mask_of(std::uint32_t hart) { return std::uint64_t{1} << hart; }
};

TEST_F(SwiTest, InitValidatesItsStorage) {
  EXPECT_EQ(swi->try_init({0}, {*lines, two_harts, *pending}).error(), reloco::error::invalid_argument);
  EXPECT_EQ(swi->try_init({32}, {*lines, two_harts, *pending}).error(), reloco::error::invalid_argument);
  EXPECT_EQ(swi->try_init({5}, {*lines, two_harts, *pending}).error(), reloco::error::capacity_exceeded);
  EXPECT_EQ(swi->try_init({4}, {*lines, two_harts, reloco::span<riscv::aclint_ipi_word>(*pending).first(1)}).error(),
            reloco::error::capacity_exceeded);
  dev->msip[0] = 1;
  init();
  EXPECT_EQ(dev->msip[0], 0u); // The calling hart's software interrupt is cleared.
  auto caps = pic.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_EQ(caps->max_sources, 4u);
  EXPECT_TRUE(caps->supports_ipi);
  EXPECT_FALSE(pic.map_intr(irq_map_data::from_gsi(5)));
  EXPECT_FALSE(pic.map_intr(irq_map_data::from_gsi(0)));
  EXPECT_FALSE(pic.map_intr(irq_map_data::from_msi(1)));
}

TEST_F(SwiTest, SendIpiPendsTheIdentityAndRaisesOnlyTheTargets) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    setup(2);
    const std::uint64_t to_3 = mask_of(3);
    ASSERT_TRUE(pic.send_ipi(reloco::span<const std::uint64_t>(&to_3, 1), {}, 2));
    EXPECT_EQ(dev->msip[0], 0u);
    EXPECT_EQ(dev->msip[1], 1u);
    EXPECT_EQ((*pending)[1].load(), 1u << 2);
    EXPECT_EQ(pic.send_ipi(reloco::span<const std::uint64_t>(&to_3, 1), irq_security_domain{1}, 2).error(),
              reloco::error::permission_denied);
    EXPECT_EQ(swi->send_to(3, 9).error(), reloco::error::out_of_range);
    EXPECT_EQ(swi->raise(4).error(), reloco::error::not_found);

    current_hart = 3;
    const auto r = swi->dispatch();
    EXPECT_EQ(r.handled, 1u);
    EXPECT_EQ(dev->msip[1], 0u); // Acknowledged.
    EXPECT_EQ(ipi_order.get()[0], 2u);
    EXPECT_EQ((*pending)[1].load(), 0u);
  }
}

TEST_F(SwiTest, OneInterruptCarriesSeveralIdentitiesLowestFirst) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    init();
    setup(1);
    setup(3);
    setup(4);
    ASSERT_TRUE(swi->send_to(0, 4));
    ASSERT_TRUE(swi->send_to(0, 1));
    ASSERT_TRUE(swi->set_pending(3, true));
    EXPECT_EQ(dev->raises, 3u);
    EXPECT_TRUE(ok(swi->pending(3)));
    const auto r = swi->dispatch();
    EXPECT_EQ(r.handled, 3u);
    EXPECT_EQ(ipi_order.get()[0], 1u);
    EXPECT_EQ(ipi_order.get()[1], 3u);
    EXPECT_EQ(ipi_order.get()[2], 4u);
    ASSERT_TRUE(swi->set_pending(4, true));
    ASSERT_TRUE(swi->set_pending(4, false));
    EXPECT_FALSE(ok(swi->pending(4)));
  }
}

TEST_F(SwiTest, AMaskedIdentityStaysPendingAndUnmaskingRaisesIt) {
  init();
  const irq_source &s = setup(2);
  ASSERT_TRUE(pic.disable_intr(s));
  ASSERT_TRUE(swi->send_to(0, 2));
  EXPECT_EQ(swi->dispatch().handled, 0u);
  EXPECT_EQ(ipi_handled, 0);
  EXPECT_TRUE(ok(swi->pending(2)));
  EXPECT_EQ(dev->msip[0], 0u);
  ASSERT_TRUE(pic.enable_intr(s));
  EXPECT_EQ(dev->msip[0], 1u); // Raised again.
  EXPECT_EQ(swi->dispatch().handled, 1u);
  EXPECT_EQ(ipi_handled, 1);
}

TEST_F(SwiTest, AnIdentityWithNoHandlerIsMasked) {
  init();
  ASSERT_TRUE(swi->set_enabled(3, true));
  ASSERT_TRUE(swi->send_to(0, 3));
  const auto r = swi->dispatch();
  EXPECT_EQ(r.unhandled, 1u);
  EXPECT_FALSE(ok(swi->enabled(3)));
}

TEST_F(SwiTest, ADeferredIdentityStaysMaskedUntilItsThreadIsDone) {
  init();
  const irq_source &s = setup(1);
  defer_next = true;
  ASSERT_TRUE(swi->send_to(0, 1));
  EXPECT_EQ(swi->dispatch().handled, 1u);
  EXPECT_FALSE(ok(swi->enabled(1)));
  EXPECT_TRUE(s.is_enabled()); // Masked for the thread, not disabled.
  defer_next = false;
  ASSERT_TRUE(swi->send_to(0, 1)); // Arrives while the thread runs.
  (void)swi->dispatch();
  EXPECT_EQ(ipi_handled, 1);
  ASSERT_TRUE(pic.post_ithread(s));
  EXPECT_TRUE(ok(swi->enabled(1)));
  EXPECT_EQ(dev->msip[0], 1u);
  (void)swi->dispatch();
  EXPECT_EQ(ipi_handled, 2);
}

TEST_F(SwiTest, IpisAreEdgesAndTakenWhereverTheyAreSent) {
  init();
  auto s = pic.map_intr(irq_map_data::from_gsi(2));
  ASSERT_TRUE(s);
  EXPECT_EQ(pic.setup_intr(*s, level, on_ipi).error(), reloco::error::invalid_argument);
  ASSERT_TRUE(pic.assign_cpu(*s, 3));
  EXPECT_EQ(s->get().target_cpu(), 3u);
  EXPECT_EQ(pic.assign_cpu(*s, 2).error(), reloco::error::not_found);
}

TEST_F(SwiTest, HartContextRaisesItAgainForIpisSentWhileOffline) {
  init();
  setup(2);
  reloco::array<std::uint32_t, mswi_t::hart_context_words()> ctx{};
  ASSERT_TRUE(swi->save_hart(ctx));
  ASSERT_TRUE(swi->try_disable_hart());
  ASSERT_TRUE(swi->send_to(0, 2)); // Sent while the hart was off...
  dev->msip[0] = 0;                // ... and the raise lost with its power.
  ASSERT_TRUE(swi->restore_hart(ctx));
  EXPECT_EQ(dev->msip[0], 1u);
  EXPECT_EQ(swi->dispatch().handled, 1u);

  // Masks across a suspend.
  reloco::array<std::uint32_t, mswi_t::context_words()> all{};
  ASSERT_TRUE(swi->save(all));
  ASSERT_TRUE(swi->set_enabled(2, false));
  ASSERT_TRUE(swi->restore(all));
  EXPECT_TRUE(ok(swi->enabled(2)));
}

TEST_F(SwiTest, SswiSetsSsipAndTheReceiverClearsItThroughSip) {
  RELOCO_UNSAFE("only this thread uses the mock registers") {
    sswi_t sswi(regs, fake_aclint::sswi, fake_sip{&*dev});
    ASSERT_TRUE(sswi.try_init({4}, {*lines, two_harts, *pending}));
    irqc_ref s_pic(sswi);
    auto s = s_pic.map_intr(irq_map_data::from_gsi(1));
    ASSERT_TRUE(s);
    ASSERT_TRUE(s_pic.setup_intr(*s, edge, on_ipi));
    const std::uint64_t to_3 = mask_of(3);
    ASSERT_TRUE(s_pic.send_ipi(reloco::span<const std::uint64_t>(&to_3, 1), {}, 1));
    EXPECT_TRUE(dev->ssip[1]);
    EXPECT_FALSE(dev->ssip[0]);
    current_hart = 3;
    reloco::array<std::uint32_t, sswi_t::hart_context_words()> ctx{};
    ASSERT_TRUE(sswi.save_hart(ctx));
    EXPECT_EQ(ctx[0], 1u); // Raised, read through sip.
    EXPECT_EQ(sswi.dispatch().handled, 1u);
    EXPECT_FALSE(dev->ssip[1]);
  }
}

TEST_F(AclintTest, ClintComposesTheTwoDevicesAtItsOffsets) {
  riscv::clint<no_sync, test_hart> clint(regs, 0);
  reloco::array<riscv::aclint_timer_slot, 2> slots{};
  reloco::array<irq::line, 3> lines{};
  reloco::array<riscv::aclint_ipi_word, 2> pending{};
  ASSERT_TRUE(clint.timer.try_init({hz}, {two_harts, slots}));
  ASSERT_TRUE(clint.ipi.try_init({2}, {lines, two_harts, pending}));
  dev->mtime = 77;
  EXPECT_EQ(ok(clint.timer.now()), 77u);
  ASSERT_TRUE(clint.timer.start_ticks(timer_mode::one_shot, 3));
  EXPECT_EQ(dev->mtimecmp[0], 80u);
  ASSERT_TRUE(clint.ipi.raise(3));
  EXPECT_EQ(dev->msip[1], 1u);
}

} // namespace
