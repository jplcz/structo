// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Frequency scaling, idle states and thermal limits, what the device tree says about them, and the drivers of each
// architecture against stand-ins for the firmware and the registers.

#include <gtest/gtest.h>
#include <structo/arch/arm/psci_client.hpp>
#include <structo/arch/riscv/sbi.hpp>
#include <structo/arch/x86/idle.hpp>
#include <structo/arch/x86/pstate.hpp>
#include <structo/fdt_writer.hpp>
#include <structo/power/cpu_frequency.hpp>
#include <structo/power/cpu_idle.hpp>
#include <structo/power/fdt_power.hpp>
#include <structo/power/thermal.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/guarded_mutex.hpp>

#include <cstdint>
#include <map>
#include <string>
#include <utility>

using namespace structo;
using namespace structo::power;

namespace {

constexpr std::uint64_t ms = 1'000'000;

/** Checks at every step that the voltage is enough for the clock. */
struct board {
  reloco::cell<std::uint32_t> khz{0}, microvolts{0};
  reloco::cell<int> changes{0};
  reloco::cell<bool> clock_fails{false}, regulator_fails{false};
  void look() const { EXPECT_GE(microvolts.get(), 500'000 + khz.get() / 4); }
};
struct clock_part {
  const board &on;
  reloco::result<void> set_rate_khz(std::uint32_t khz) const noexcept {
    if (on.clock_fails.get())
      return reloco::unexpected(reloco::error::io_error);
    on.khz.set(khz);
    on.changes.set(on.changes.get() + 1);
    on.look();
    return {};
  }
};
struct regulator_part {
  const board &on;
  reloco::result<void> set_microvolts(std::uint32_t v) const noexcept {
    if (on.regulator_fails.get())
      return reloco::unexpected(reloco::error::io_error);
    on.microvolts.set(v);
    on.look();
    return {};
  }
};
constexpr reloco::array<operating_point, 4> points{
    {{400'000, 600'000}, {800'000, 700'000}, {1'200'000, 800'000}, {1'600'000, 900'000}}};

} // namespace

TEST(BusyTracker, MeasuresWork) {
  busy_tracker t(0, 1000);
  EXPECT_EQ(t.utilization(0), 0u);
  EXPECT_EQ(t.utilization(1000), 1024u); // the last window counts at once
  // A quarter of each window.
  for (std::uint64_t w = 1; w < 30; ++w) {
    t.enter_idle(w * 1000 + 250);
    t.leave_idle((w + 1) * 1000);
  }
  EXPECT_NEAR(static_cast<int>(t.utilization(30'000)), 256, 6);
  // The same work at half the speed takes half of the time.
  t.set_speed(30'000, 512);
  for (std::uint64_t w = 30; w < 60; ++w) {
    t.enter_idle(w * 1000 + 500);
    t.leave_idle((w + 1) * 1000);
  }
  EXPECT_NEAR(static_cast<int>(t.utilization(60'000)), 256, 6);
  t.enter_idle(60'000);
  EXPECT_EQ(t.utilization(60'000'000'000), 0u); // a long sleep takes no long time to account for
  t.leave_idle(60'000'000'000);
  EXPECT_EQ(t.utilization(120'000'000'000), 512u);
  EXPECT_EQ(t.utilization(5), 512u); // time never runs backwards
}

TEST(CpuFrequency, FollowsTheWork) {
  const board b;
  const clock_part clock{b};
  const regulator_part regulator{b};
  const voltage_scaled_clock supply(clock, regulator);
  cpu_frequency domain(points, supply);
  EXPECT_EQ(domain.update(0, 0).error(), reloco::error::not_initialized);
  ASSERT_TRUE(domain.start());
  EXPECT_EQ(b.khz.get(), 1'600'000u);
  EXPECT_EQ(domain.speed(), 1024u);
  // Less to do has to last before it gets slower.
  EXPECT_EQ(domain.update(1 * ms, 100).value_or(true), false);
  EXPECT_EQ(domain.update(19 * ms, 100).value_or(true), false);
  EXPECT_EQ(domain.update(21 * ms, 100).value_or(false), true);
  EXPECT_EQ(b.khz.get(), 400'000u);
  EXPECT_EQ(b.microvolts.get(), 600'000u);
  EXPECT_EQ(domain.speed(), 256u);
  // More: soon. 25% more than 700 of 1024 is 1367 MHz.
  EXPECT_EQ(domain.update(21 * ms + 100, 700).value_or(true), false);
  EXPECT_EQ(domain.update(22 * ms, 700).value_or(false), true);
  EXPECT_EQ(b.khz.get(), 1'600'000u);
  // A peak in between starts the wait again.
  EXPECT_EQ(domain.update(35 * ms, 100).value_or(true), false);
  EXPECT_EQ(domain.update(36 * ms, 1000).value_or(true), false);
  EXPECT_EQ(domain.update(50 * ms, 100).value_or(true), false);
  EXPECT_EQ(domain.update(57 * ms, 100).value_or(false), true);
}

TEST(CpuFrequency, KeepsToLimits) {
  const board b;
  const clock_part clock{b};
  const regulator_part regulator{b};
  const voltage_scaled_clock supply(clock, regulator);
  cpu_frequency domain(points, supply);
  ASSERT_TRUE(domain.start());
  domain.limit(1);
  EXPECT_EQ(domain.update(1, 1024).value_or(false), true); // cooling does not wait
  EXPECT_EQ(domain.current(), 1u);
  domain.require(3);
  EXPECT_EQ(domain.update(2, 1024).value_or(true), false); // and comes first
  domain.limit(99);
  EXPECT_EQ(domain.update(3, 0).value_or(false), true);
  EXPECT_EQ(domain.current(), 3u);
  domain.require(0);
  // A driver that fails leaves all as it was, and is asked again.
  b.clock_fails.set(true);
  EXPECT_EQ(domain.update(100 * ms, 0).error(), reloco::error::io_error);
  EXPECT_EQ(domain.current(), 3u);
  b.clock_fails.set(false);
  EXPECT_EQ(domain.update(101 * ms, 0).value_or(false), true);
  b.regulator_fails.set(true);
  EXPECT_EQ(domain.update(200 * ms, 1024).error(), reloco::error::io_error);
  EXPECT_EQ(b.khz.get(), 400'000u);

  constexpr reloco::array<operating_point, 2> wrong{{{800'000}, {400'000}}};
  cpu_frequency bad(wrong, supply);
  EXPECT_EQ(bad.start().error(), reloco::error::invalid_argument);
  cpu_frequency none(reloco::span<const operating_point>(), supply);
  EXPECT_EQ(none.start().error(), reloco::error::invalid_argument);
  none.limit(3);
  EXPECT_EQ(none.speed(), 1024u);
}

namespace {
constexpr reloco::array<idle_state, 3> states{
    {{"wfi", 1'000, 1'000}, {"retention", 30'000, 100'000, 1}, {"off", 800'000, 3'000'000, 0x10000, true, true}}};
}

TEST(IdleGovernor, LearnsWhoWakesTheCpu) {
  idle_governor<> g;
  EXPECT_EQ(g.select(states, 500), 0u);
  EXPECT_EQ(g.select(states, 200'000), 1u);
  EXPECT_EQ(g.select(states, 10 * ms), 2u);
  EXPECT_EQ(g.select(states, 10 * ms, 100'000), 1u); // the latency limit
  EXPECT_EQ(g.select(states, 10 * ms, 0), 0u);
  // An interrupt every 150 us, whatever the timer says.
  for (int i = 0; i < 20; ++i) {
    (void)g.select(states, 10 * ms);
    g.record(150'000);
  }
  EXPECT_EQ(g.select(states, 10 * ms), 1u);
  // Now every 20 us.
  for (int i = 0; i < 20; ++i) {
    (void)g.select(states, 10 * ms);
    g.record(20'000);
  }
  EXPECT_EQ(g.select(states, 10 * ms), 0u);
  EXPECT_EQ(g.select(states, 500), 0u);
  // And quiet again: it dares to sleep deeply soon.
  int rounds = 0;
  while (g.select(states, 10 * ms) != 2 && rounds < 30) {
    g.record(10 * ms);
    ++rounds;
  }
  EXPECT_LT(rounds, 12);
  // One early wakeup changes nothing.
  for (int i = 0; i < 10; ++i) {
    (void)g.select(states, 10 * ms);
    g.record(10 * ms);
  }
  (void)g.select(states, 10 * ms);
  g.record(5'000);
  EXPECT_EQ(g.select(states, 10 * ms), 2u);

  idle_governor<2> small; // knows only the first two
  EXPECT_EQ(small.select(states, 10 * ms), 1u);
  small.record(ms);
  idle_governor<> none;
  EXPECT_EQ(none.select({}, 5), 0u);
  none.record(5);
}

TEST(ThermalZone, CoolsStepByStep) {
  constexpr reloco::array<thermal_trip, 3> trips{
      {{85'000, 2'000, trip_kind::passive}, {92'000, 2'000, trip_kind::hot}, {105'000, 0, trip_kind::critical}}};
  thermal_zone zone(trips, 3);
  EXPECT_EQ(zone.update(60'000).level, 0u);
  EXPECT_EQ(zone.poll_ms(), 1000u);
  EXPECT_EQ(zone.update(85'000).level, 1u);
  EXPECT_EQ(zone.poll_ms(), 100u);
  EXPECT_EQ(zone.update(87'000).level, 2u);
  EXPECT_EQ(zone.update(86'000).level, 2u); // it falls: that is enough
  EXPECT_EQ(zone.update(84'000).level, 2u); // in the hysteresis
  EXPECT_EQ(zone.update(82'000).level, 1u);
  EXPECT_EQ(zone.update(81'000).level, 0u);
  EXPECT_FALSE(zone.state().hot);
  EXPECT_EQ(zone.update(95'000).level, 3u); // far above
  EXPECT_TRUE(zone.state().hot);
  EXPECT_TRUE(zone.update(91'000).hot);
  EXPECT_FALSE(zone.update(89'000).hot);
  EXPECT_FALSE(zone.state().critical);
  EXPECT_TRUE(zone.update(105'000).critical);
  EXPECT_TRUE(zone.update(20'000).critical);
  EXPECT_EQ(zone.state().level, 3u);
}

namespace {

struct tree {
  reloco::array<std::byte, 4096> storage{};
  std::size_t size = 0;
};

const tree &example() {
  static const tree made = [] {
    tree t;
    auto w = fdt::fdt_writer::try_create(t.storage.as_span()).value();
    const auto ok = [](const auto &r) { EXPECT_TRUE(r.has_value()); };
    const auto cells = [&ok](fdt::fdt_writer &to, reloco::string_view name, std::initializer_list<std::uint32_t> v) {
      reloco::array<std::uint32_t, 8> a{};
      std::size_t n = 0;
      for (const std::uint32_t x : v)
        a[n++] = x;
      ok(to.property_u32_array(name, a.as_span().first(n)));
    };
    ok(w.begin_node(""));
    ok(w.begin_node("cpus"));
    cells(w, "#address-cells", {2});
    cells(w, "#size-cells", {0});
    for (const std::uint32_t id : {0u, 0x100u}) {
      ok(w.begin_node(id == 0 ? "cpu@0" : "cpu@100"));
      cells(w, "reg", {0, id});
      if (id != 0) {
        cells(w, "cpu-idle-states", {5, 6, 7});
        cells(w, "operating-points-v2", {9});
      }
      ok(w.end_node());
    }
    ok(w.begin_node("idle-states"));
    ok(w.begin_node("cpu-retention"));
    ok(w.property_string("compatible", "arm,idle-state"));
    cells(w, "arm,psci-suspend-param", {1});
    cells(w, "entry-latency-us", {20});
    cells(w, "exit-latency-us", {40});
    cells(w, "min-residency-us", {80});
    cells(w, "phandle", {5});
    ok(w.end_node());
    ok(w.begin_node("cpu-off"));
    cells(w, "phandle", {6});
    ok(w.property_string("idle-state-name", "deep"));
    cells(w, "riscv,sbi-suspend-param", {0x90000000});
    cells(w, "wakeup-latency-us", {500});
    cells(w, "entry-latency-us", {250});
    cells(w, "exit-latency-us", {500});
    cells(w, "min-residency-us", {2000});
    ok(w.property_empty("local-timer-stop"));
    ok(w.end_node());
    ok(w.begin_node("broken"));
    cells(w, "phandle", {7});
    ok(w.property_string("status", "disabled"));
    ok(w.end_node());
    ok(w.end_node());
    ok(w.end_node());
    ok(w.begin_node("opp-table"));
    ok(w.property_string("compatible", "operating-points-v2"));
    cells(w, "phandle", {9});
    for (const std::uint32_t mhz : {1200u, 600u, 5000u, 1800u}) {
      const std::string name = "opp-" + std::to_string(mhz);
      ok(w.begin_node(name));
      const std::uint64_t hz = std::uint64_t{mhz} * 1'000'000;
      cells(w, "opp-hz", {static_cast<std::uint32_t>(hz >> 32), static_cast<std::uint32_t>(hz)});
      cells(w, "opp-microvolt", {500'000 + mhz * 100, 1, 2});
      cells(w, "opp-microwatt", {mhz * 1000});
      if (mhz == 1800)
        ok(w.property_empty("turbo-mode"));
      ok(w.end_node());
    }
    ok(w.end_node());
    ok(w.begin_node("thermal-zones"));
    ok(w.begin_node("gpu-thermal"));
    ok(w.end_node());
    ok(w.begin_node("cpu-thermal"));
    cells(w, "polling-delay", {2000});
    cells(w, "polling-delay-passive", {250});
    ok(w.begin_node("trips"));
    ok(w.begin_node("alert"));
    cells(w, "temperature", {70'000});
    cells(w, "hysteresis", {2'000});
    ok(w.property_string("type", "passive"));
    ok(w.end_node());
    ok(w.begin_node("crit"));
    cells(w, "temperature", {95'000});
    ok(w.property_string("type", "critical"));
    ok(w.end_node());
    ok(w.end_node());
    ok(w.begin_node("cooling-maps"));
    ok(w.begin_node("map0"));
    ok(w.end_node());
    ok(w.end_node());
    ok(w.end_node());
    ok(w.end_node());
    ok(w.end_node());
    t.size = std::move(w).finish().value().size();
    return t;
  }();
  return made;
}

} // namespace

TEST(FdtPower, ReadsWhatACpuCan) {
  const auto reader = fdt::fdt_reader::try_create(example().storage.as_span().first(example().size)).value();
  EXPECT_EQ(read_cpu_power(reader, 3).error(), reloco::error::not_found);
  const auto plain = read_cpu_power(reader, 0);
  ASSERT_TRUE(plain);
  EXPECT_EQ(plain->operating_points, 0u);
  EXPECT_TRUE(plain->idle_states.empty());
  const auto cpu = read_cpu_power(reader, 0x100);
  ASSERT_TRUE(cpu);

  reloco::array<operating_point, 4> storage{};
  const auto table = read_operating_points(reader, cpu->operating_points, storage);
  ASSERT_TRUE(table);
  ASSERT_EQ(table->size(), 3u);
  EXPECT_EQ((*table)[0].khz, 600'000u);
  EXPECT_EQ((*table)[0].microvolts, 560'000u);
  EXPECT_EQ((*table)[0].milliwatts, 600u);
  EXPECT_EQ((*table)[1].khz, 1'200'000u);
  EXPECT_EQ((*table)[2].khz, 5'000'000u); // more than 32 bits of Hz
  EXPECT_EQ(read_operating_points(reader, 0, storage).error(), reloco::error::not_found);
  EXPECT_EQ(read_operating_points(reader, 9, storage.as_span().first(2)).error(), reloco::error::capacity_exceeded);

  reloco::array<idle_state, 4> idle{};
  const auto found = read_idle_states(reader, cpu->idle_states, idle);
  ASSERT_TRUE(found);
  ASSERT_EQ(found->size(), 3u);
  EXPECT_EQ((*found)[0].name, "wfi");
  EXPECT_EQ((*found)[1].exit_latency_ns, 60'000u);
  EXPECT_EQ((*found)[1].target_residency_ns, 80'000u);
  EXPECT_FALSE((*found)[1].loses_context);
  EXPECT_EQ((*found)[2].parameter, 0x90000000u);
  EXPECT_EQ((*found)[2].exit_latency_ns, 500'000u);
  EXPECT_TRUE((*found)[2].stops_timer);
  EXPECT_TRUE((*found)[2].loses_context);
  EXPECT_EQ(read_idle_states(reader, cpu->idle_states, idle.as_span().first(3)).error(),
            reloco::error::capacity_exceeded);
}

TEST(FdtPower, ReadsThermalZones) {
  const auto reader = fdt::fdt_reader::try_create(example().storage.as_span().first(example().size)).value();
  reloco::array<thermal_trip, 4> storage{};
  const auto zone = read_thermal_zone(reader, "cpu-thermal", storage);
  ASSERT_TRUE(zone);
  ASSERT_EQ(zone->trips.size(), 2u);
  EXPECT_EQ(zone->trips[0].millicelsius, 70'000);
  EXPECT_EQ(zone->trips[0].hysteresis, 2'000);
  EXPECT_EQ(zone->trips[1].kind, trip_kind::critical);
  EXPECT_EQ(zone->options.poll_ms, 2000u);
  EXPECT_EQ(zone->options.hot_poll_ms, 250u);
  EXPECT_EQ(read_thermal_zone(reader, "gpu-thermal", storage).value().trips.size(), 0u);
  EXPECT_EQ(read_thermal_zone(reader, "none", storage).error(), reloco::error::not_found);
  EXPECT_EQ(read_thermal_zone(reader, "cpu-thermal", storage.as_span().first(1)).error(),
            reloco::error::capacity_exceeded);
}

namespace {

/** What the firmware was asked last, and what it says. */
struct firmware {
  reloco::array<std::uint64_t, 4> asked{};
  std::int64_t answer = 0;
};
const reloco::guarded_mutex<firmware> fake;

struct fake_conduit {
  static std::uintptr_t call(std::uint32_t f, std::uintptr_t a, std::uintptr_t b, std::uintptr_t c) noexcept {
    fake.lock()->asked = {f, a, b, c};
    return static_cast<std::uintptr_t>(static_cast<std::uint32_t>(fake.lock()->answer));
  }
};
struct fake_ecall {
  riscv::sbi::sbiret call(std::uint32_t eid, std::uint32_t fid, std::uint64_t a0, std::uint64_t a1, std::uint64_t a2,
                          std::uint64_t, std::uint64_t, std::uint64_t) noexcept {
    fake.lock()->asked = {(std::uint64_t{eid} << 32) | fid, a0, a1, a2};
    return {fake.lock()->answer, 5};
  }
};

const reloco::guarded_mutex<std::map<std::uint32_t, std::uint64_t>> registers;
struct fake_msrs {
  static std::uint64_t read(std::uint32_t r) noexcept { return (*registers.lock())[r]; }
  static void write(std::uint32_t r, std::uint64_t v) noexcept { (*registers.lock())[r] = v; }
};

} // namespace

TEST(PsciClient, CallsTheFirmware) {
  using psci = arch::arm::psci_client<fake_conduit>;
  constexpr std::uint32_t wide = sizeof(std::uintptr_t) == 8 ? 0x4000'0000 : 0;
  fake.lock()->answer = 0;
  EXPECT_TRUE(psci::cpu_on(0x101, 0x4000'0000, 7));
  EXPECT_EQ(fake.lock()->asked, (reloco::array<std::uint64_t, 4>{0x8400'0003 + wide, 0x101, 0x4000'0000, 7}));
  EXPECT_TRUE(psci::cpu_suspend(0x10001, 0x1000, 9));
  EXPECT_EQ(fake.lock()->asked, (reloco::array<std::uint64_t, 4>{0x8400'0001 + wide, 0x10001, 0x1000, 9}));
  EXPECT_TRUE(psci::system_suspend(0x2000, 3));
  EXPECT_EQ(fake.lock()->asked[0], 0x8400'000Eu + wide);
  psci::system_reset();
  EXPECT_EQ(fake.lock()->asked[0], 0x8400'0009u);
  psci::system_off();
  EXPECT_EQ(fake.lock()->asked[0], 0x8400'0008u);
  fake.lock()->answer = -4;
  EXPECT_EQ(psci::cpu_on(1, 0, 0).error(), reloco::error::already_exists);
  fake.lock()->answer = -1;
  EXPECT_FALSE(psci::has(psci::function::system_suspend));
  EXPECT_EQ(fake.lock()->asked[1], 0x8400'000Eu + wide);
  EXPECT_EQ(psci::cpu_suspend(0).error(), reloco::error::unsupported_operation);
  fake.lock()->answer = 1;
  EXPECT_EQ(psci::affinity_info(1).value(), arch::arm::psci_affinity_state::off);
  fake.lock()->answer = 0x10001;
  EXPECT_EQ(psci::version().major, 1);
  EXPECT_EQ(psci::version().minor, 1);
  EXPECT_TRUE(psci::is_power_down(0x10000));
  EXPECT_FALSE(psci::is_power_down(0x10000, true));
}

TEST(SbiPower, SuspendAndSpeed) {
  riscv::sbi::client<fake_ecall> sbi{fake_ecall{}};
  fake.lock()->answer = 0;
  ASSERT_TRUE(sbi.hart_suspend(riscv::sbi::suspend_default_non_retentive, 0x8020'0000, 4));
  EXPECT_EQ(fake.lock()->asked, (reloco::array<std::uint64_t, 4>{0x48534D'0000'0003, 0x8000'0000, 0x8020'0000, 4}));
  ASSERT_TRUE(sbi.system_suspend(0x8020'0000, 4));
  EXPECT_EQ(fake.lock()->asked, (reloco::array<std::uint64_t, 4>{0x5355'5350'0000'0000, 0, 0x8020'0000, 4}));
  EXPECT_EQ(sbi.cppc_read(riscv::sbi::cppc_register::highest_performance).value(), 5u);
  ASSERT_TRUE(sbi.cppc_write(riscv::sbi::cppc_register::desired_performance, 80));
  EXPECT_EQ(fake.lock()->asked, (reloco::array<std::uint64_t, 4>{0x4350'5043'0000'0003, 5, 80, 0}));
  fake.lock()->answer = -2;
  EXPECT_EQ(sbi.cppc_probe(riscv::sbi::cppc_register::nominal_frequency).error(), reloco::error::unsupported_operation);
}

TEST(X86Power, IdleStates) {
  reloco::array<idle_state, 8> storage{};
  arch::x86::mwait_leaf leaf;
  EXPECT_TRUE(arch::x86::mwait_states(leaf, storage).empty());
  leaf.ecx = 3;
  leaf.edx = 0x0010'0220; // C1 and C2 with two kinds each, C5 with one
  const auto found = arch::x86::mwait_states(leaf, storage);
  ASSERT_EQ(found.size(), 3u);
  EXPECT_EQ(found[0].name, "C1");
  EXPECT_EQ(found[0].parameter, 0u);
  EXPECT_FALSE(found[0].stops_timer);
  EXPECT_EQ(found[1].parameter, 0x10u);
  EXPECT_TRUE(found[1].stops_timer);
  EXPECT_EQ(found[2].name, "C5");
  EXPECT_EQ(found[2].parameter, 0x40u);
  EXPECT_FALSE(arch::x86::mwait_states(leaf, storage, true)[2].stops_timer);
  EXPECT_EQ(arch::x86::mwait_states(leaf, storage.as_span().first(1)).size(), 1u);
}

TEST(X86Power, Speeds) {
  reloco::array<operating_point, 64> storage{};
  const arch::x86::intel_hwp<fake_msrs> hwp;
  EXPECT_FALSE(hwp.enable());               // no capabilities
  (*registers.lock())[0x771] = 0x080C'1E2A; // 0.8 to 4.2 GHz
  ASSERT_TRUE(hwp.enable());
  const auto all = hwp.points(storage);
  ASSERT_EQ(all.size(), 35u);
  EXPECT_EQ(all[0].khz, 800'000u);
  EXPECT_EQ(all[34].khz, 4'200'000u);
  ASSERT_TRUE(hwp.set(all[10]));
  EXPECT_EQ((*registers.lock())[0x774], 0x8000'1208u);
  const auto few = hwp.points(storage.as_span().first(5));
  EXPECT_EQ(few[0].khz, 800'000u);
  EXPECT_EQ(few[4].khz, 4'200'000u);
  EXPECT_FALSE(hwp.set(operating_point{50'000}));

  const arch::x86::intel_pstate<fake_msrs> older;
  (*registers.lock())[0xCE] = 0x0000'0800'0000'1C00;
  EXPECT_EQ(older.points(storage).size(), 21u);
  (*registers.lock())[0x199] = 0x1'0000'0000;
  ASSERT_TRUE(older.set(operating_point{2'000'000}));
  EXPECT_EQ((*registers.lock())[0x199], 0x1'0000'1400u);

  const arch::x86::amd_pstate<fake_msrs> amd;
  (*registers.lock())[0xC001'0061] = 0x20;
  (*registers.lock())[0xC001'0064] = 0x8000'0000'0000'0898; // 152 * 200 / 8 = 3800 MHz
  (*registers.lock())[0xC001'0065] = 0x8000'0000'0000'0A8C; // 140 * 200 / 10 = 2800 MHz
  (*registers.lock())[0xC001'0066] = 0x8000'0000'0000'0C84; // 132 * 200 / 12 = 2200 MHz
  const auto three = amd.points(storage);
  ASSERT_EQ(three.size(), 3u);
  EXPECT_EQ(three[0].khz, 2'200'000u);
  EXPECT_EQ(three[2].khz, 3'800'000u);
  ASSERT_TRUE(amd.set(three[1]));
  EXPECT_EQ((*registers.lock())[0xC001'0062], 1u);
  EXPECT_EQ(amd.set(operating_point{1}).error(), reloco::error::not_found);
  cpu_frequency domain(three, amd);
  ASSERT_TRUE(domain.start());
  EXPECT_EQ((*registers.lock())[0xC001'0062], 0u);
}
