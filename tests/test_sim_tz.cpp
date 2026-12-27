// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <reloco/cell.hpp>
#include <structo/arch/arm/tzasc400.hpp>
#include <structo/arch/arm/tzpc.hpp>
#include <structo/sim/blocks/tzasc400.hpp>
#include <structo/sim/blocks/tzpc.hpp>
#include <structo/sim/bus.hpp>
#include <structo/sim/bus_io_space.hpp>

using namespace structo::sim;
namespace arm = structo::arch::arm;
using reloco::error;

namespace {

constexpr std::uint64_t tzc_base = 0x1200'0000;
constexpr std::uint64_t tzpc_base = 0x0a00'0000;
constexpr std::uint64_t dram_base = 0x8000'0000;
constexpr std::uint64_t dram_size = 0x10'0000;

using test_bus = bus<8, 4>;

// A one-word "DRAM": enough to see whether an access reached the target.
struct ram {
  reloco::cell<std::uint32_t> word{0};
  reloco::cell<unsigned> accesses{0};

  bus_status access(std::uint64_t, txn &t) const noexcept {
    accesses.set(accesses.get() + 1);
    if (t.write)
      word.set(static_cast<std::uint32_t>(t.data & 0xffff'ffffu));
    else
      t.data = word.get();
    return bus_status::ok;
  }
};

// Unwraps a result that the test expects to hold a value.
template <typename T> T ok(reloco::result<T> r) {
  EXPECT_TRUE(r);
  return r ? *r : T{};
}

struct irq_probe {
  bool level = false;
  unsigned edges = 0;
  void operator()(bool l) noexcept {
    level = l;
    ++edges;
  }
};

struct tzc_fixture : ::testing::Test {
  tzasc400 tzc;
  ram mem;
  tzasc400_guard guard{tzc, device(mem, dram_size, "ram"), 0};
  test_bus bus;
  bus_io_space<test_bus> secure{bus, security_state::secure, 0};
  structo::io_space_ref<structo::device_io_space> regs{secure};
  arm::tzasc400 drv{regs, tzc_base};

  void SetUp() override {
    ASSERT_TRUE(bus.try_map(tzc_base, tzc.registers()));
    ASSERT_TRUE(bus.try_map(dram_base, guard.as_device("dram")));
    ASSERT_TRUE(drv.probe());
  }

  // Region 1 = first 32 KiB of DRAM, NSAID 1 read+write; background denies the non-secure world.
  void program_basic(arm::tzc400::action a) {
    ASSERT_TRUE(drv.try_configure_background(arm::tzc400::region_sec::read_write, 0, 0));
    arm::tzc400::region_config c;
    c.base = dram_base;
    c.size = arm::tzc400::granule;
    c.secure = arm::tzc400::region_sec::read_write;
    c.nsaid_read = 0b10;
    c.nsaid_write = 0b10;
    ASSERT_TRUE(drv.try_configure_region(1, c));
    ASSERT_TRUE(drv.try_set_action(a));
  }
};

} // namespace

TEST_F(tzc_fixture, ProbeReportsConfig) {
  const auto i = drv.try_info();
  ASSERT_TRUE(i);
  EXPECT_EQ(i->filters, 4u);
  EXPECT_EQ(i->regions, 9u);
  EXPECT_EQ(i->address_width, 40u);
  const auto id = drv.try_peripheral_id();
  ASSERT_TRUE(id);
  EXPECT_EQ(*id & 0xfffu, 0x460u);
}

TEST_F(tzc_fixture, ConfigClamped) {
  tzasc400 small(tzasc400_config{9, 3, 32});
  EXPECT_EQ(small.config().filters, 4u);
  EXPECT_EQ(small.config().regions, 3u);
  test_bus b;
  ASSERT_TRUE(b.try_map(tzc_base, small.registers()));
  bus_io_space<test_bus> port(b);
  structo::io_space_ref<structo::device_io_space> r(port);
  arm::tzasc400 d(r, tzc_base);
  ASSERT_TRUE(d.probe());
  arm::tzc400::region_config c;
  c.base = 0;
  c.size = arm::tzc400::granule;
  EXPECT_TRUE(d.try_configure_region(2, c));
  EXPECT_EQ(d.try_configure_region(3, c).error(), error::out_of_range); // absent region
}

TEST_F(tzc_fixture, RegionValidation) {
  arm::tzc400::region_config c;
  c.base = dram_base + 0x1000; // not 32 KiB aligned
  c.size = arm::tzc400::granule;
  EXPECT_EQ(drv.try_configure_region(1, c).error(), error::invalid_argument);
  c.base = dram_base;
  c.size = 0;
  EXPECT_EQ(drv.try_configure_region(1, c).error(), error::invalid_argument);
  c.size = arm::tzc400::granule;
  EXPECT_EQ(drv.try_configure_region(0, c).error(), error::out_of_range);
  EXPECT_EQ(drv.try_configure_region(9, c).error(), error::out_of_range);
}

TEST_F(tzc_fixture, NonSecureAllowedInsideRegionOnly) {
  program_basic(arm::tzc400::action::error);
  // NSAID 1 inside region 1.
  EXPECT_EQ(bus.write(dram_base + 0x100, 4, 0xabcd, security_state::non_secure, 1), bus_status::ok);
  EXPECT_EQ(mem.word.get(), 0xabcdu);
  // Outside region 1 the background region grants non-secure nothing.
  EXPECT_EQ(bus.write(dram_base + 0x10000, 4, 1, security_state::non_secure, 1), bus_status::denied);
  // Wrong NSAID inside the region.
  EXPECT_EQ(bus.read(dram_base + 0x100, 4, security_state::non_secure, 0).status, bus_status::denied);
  // Secure world is unaffected.
  EXPECT_EQ(bus.read(dram_base + 0x10000, 4, security_state::secure, 0).status, bus_status::ok);
}

TEST_F(tzc_fixture, HighestRegionWins) {
  program_basic(arm::tzc400::action::error);
  arm::tzc400::region_config c;
  c.base = dram_base; // overlaps region 1, higher number
  c.size = arm::tzc400::granule;
  c.secure = arm::tzc400::region_sec::read; // secure read-only, no NS access
  ASSERT_TRUE(drv.try_configure_region(2, c));
  EXPECT_EQ(bus.read(dram_base + 4, 4, security_state::non_secure, 1).status, bus_status::denied);
  EXPECT_EQ(bus.read(dram_base + 4, 4, security_state::secure, 0).status, bus_status::ok);
  EXPECT_EQ(bus.write(dram_base + 4, 4, 1, security_state::secure, 0), bus_status::denied);
  ASSERT_TRUE(drv.try_disable_region(2)); // region 1 shows through again
  EXPECT_EQ(bus.write(dram_base + 4, 4, 1, security_state::non_secure, 1), bus_status::ok);
}

TEST_F(tzc_fixture, ErrorReactionRecordsFailureAndRaisesIrq) {
  const test_cell<irq_probe> irq{};
  RELOCO_UNSAFE("the line is not raised after the test body") { tzc.irq().connect(test_pin(*irq)); }
  program_basic(arm::tzc400::action::error_interrupt);
  mem.accesses.set(0);
  EXPECT_EQ(bus.write(dram_base + 0x20000, 4, 5, security_state::non_secure, 3), bus_status::denied);
  EXPECT_EQ(mem.accesses.get(), 0u); // never reached the target
  EXPECT_TRUE(irq->level);
  EXPECT_EQ(ok(drv.try_interrupt_status()), 1u);
  const auto f = drv.try_read_failure(0);
  ASSERT_TRUE(f);
  EXPECT_EQ(f->address, dram_base + 0x20000);
  EXPECT_TRUE(f->write);
  EXPECT_TRUE(f->non_secure);
  EXPECT_EQ(f->id, 3u);

  // A second failure before the first is cleared: overrun bit, first record kept.
  EXPECT_EQ(bus.read(dram_base + 0x30000, 4, security_state::non_secure, 2).status, bus_status::denied);
  EXPECT_EQ(ok(drv.try_overrun_status()), 1u);
  EXPECT_EQ(ok(drv.try_read_failure(0)).address, dram_base + 0x20000);

  ASSERT_TRUE(drv.try_clear_interrupts(1));
  EXPECT_FALSE(irq->level);
  EXPECT_EQ(ok(drv.try_interrupt_status()), 0u);
  EXPECT_EQ(ok(drv.try_overrun_status()), 0u);
  // Re-armed: the next failure is recorded again.
  EXPECT_EQ(bus.read(dram_base + 0x40000, 4, security_state::non_secure, 2).status, bus_status::denied);
  EXPECT_EQ(ok(drv.try_read_failure(0)).address, dram_base + 0x40000);
}

TEST_F(tzc_fixture, SilentReactionIsRazWi) {
  program_basic(arm::tzc400::action::interrupt);
  const test_cell<irq_probe> irq{};
  RELOCO_UNSAFE("the line is not raised after the test body") { tzc.irq().connect(test_pin(*irq)); }
  mem.word.set(0x1234);
  mem.accesses.set(0);
  const auto r = bus.read(dram_base + 0x20000, 4, security_state::non_secure, 1);
  EXPECT_EQ(r.status, bus_status::ok);
  EXPECT_EQ(r.value, 0u);
  EXPECT_EQ(bus.write(dram_base + 0x20000, 4, 9, security_state::non_secure, 1), bus_status::ok);
  EXPECT_EQ(mem.accesses.get(), 0u);
  EXPECT_EQ(mem.word.get(), 0x1234u);
  EXPECT_TRUE(irq->level); // interrupt still raised
}

TEST_F(tzc_fixture, NoInterruptWhenActionHasNone) {
  program_basic(arm::tzc400::action::error);
  EXPECT_EQ(bus.read(dram_base + 0x20000, 4, security_state::non_secure, 1).status, bus_status::denied);
  EXPECT_FALSE(tzc.irq().level());
  EXPECT_EQ(ok(drv.try_interrupt_status()), 1u); // still recorded
}

TEST_F(tzc_fixture, ClosedGateBlocksEverything) {
  program_basic(arm::tzc400::action::error);
  ASSERT_TRUE(drv.try_set_gate(0xe)); // close filter 0
  EXPECT_EQ(ok(drv.try_gate_status()), 0xeu);
  EXPECT_EQ(bus.read(dram_base, 4, security_state::secure, 0).status, bus_status::denied);
  ASSERT_TRUE(drv.try_set_gate(0xf));
  EXPECT_EQ(bus.read(dram_base, 4, security_state::secure, 0).status, bus_status::ok);
}

TEST_F(tzc_fixture, RegionFilterEnableSelectsFilter) {
  program_basic(arm::tzc400::action::error);
  arm::tzc400::region_config c;
  c.base = dram_base + 0x20000;
  c.size = arm::tzc400::granule;
  c.secure = arm::tzc400::region_sec::none; // secure world blocked...
  c.filters = 0b10;                          // ...but only on filter 1, which guards nothing here
  ASSERT_TRUE(drv.try_configure_region(3, c));
  EXPECT_EQ(bus.read(dram_base + 0x20000, 4, security_state::secure, 0).status, bus_status::ok);
}

TEST_F(tzc_fixture, RegistersSecureOnly) {
  EXPECT_EQ(bus.read(tzc_base, 4, security_state::non_secure, 0).status, bus_status::denied);
  tzc.set_secure_only_registers(false);
  EXPECT_EQ(bus.read(tzc_base, 4, security_state::non_secure, 0).status, bus_status::ok);
}

TEST_F(tzc_fixture, RegisterSemantics) {
  // Region 0 base/top are read-only; low 15 bits of region base/top are fixed.
  EXPECT_EQ(bus.write(tzc_base + 0x100, 4, 0x1234'0000, security_state::secure, 0), bus_status::ok);
  EXPECT_EQ(bus.read(tzc_base + 0x100, 4).value, 0u);
  EXPECT_EQ(bus.write(tzc_base + 0x120, 4, 0x1234'ffff, security_state::secure, 0), bus_status::ok);
  EXPECT_EQ(bus.read(tzc_base + 0x120, 4).value, 0x1234'8000u);
  EXPECT_EQ(bus.write(tzc_base + 0x128, 4, 0x1234'0000, security_state::secure, 0), bus_status::ok);
  EXPECT_EQ(bus.read(tzc_base + 0x128, 4).value, 0x1234'7fffu);
  // Build config and ids are read-only.
  const auto bc = bus.read(tzc_base, 4).value;
  EXPECT_EQ(bus.write(tzc_base, 4, 0, security_state::secure, 0), bus_status::ok);
  EXPECT_EQ(bus.read(tzc_base, 4).value, bc);
  // Reset restores power-on state (gates open, regions off).
  tzc.reset();
  EXPECT_EQ(ok(drv.try_gate_status()), 0xfu);
  EXPECT_EQ(bus.read(tzc_base + 0x120, 4).value, 0u);
}

TEST_F(tzc_fixture, BusFilterAttach) {
  tzasc400 other;
  test_bus b;
  ram m;
  ASSERT_TRUE(b.try_map(dram_base, device(m, dram_size)));
  ASSERT_TRUE(other.attach(b, 0));
  EXPECT_EQ(other.attach(b, 7).error(), error::invalid_argument);
  // Power-on: background permits the secure world and every NSAID.
  EXPECT_EQ(b.read(dram_base, 4, security_state::non_secure, 5).status, bus_status::ok);
  // Close the gate: the bus filter denies.
  other.bank().set_value(detail::tzasc_idx_gate, 0xe);
  EXPECT_EQ(b.read(dram_base, 4, security_state::secure, 0).status, bus_status::denied);
}

// ------------------------------------------------------------------------------------------------ TZPC

namespace {
struct tzpc_fixture : ::testing::Test {
  tzpc pc;
  ram uart;
  test_bus bus;
  bus_io_space<test_bus> secure{bus, security_state::secure, 0};
  structo::io_space_ref<structo::device_io_space> regs{secure};
  arm::tzpc drv{regs, tzpc_base};

  void SetUp() override {
    ASSERT_TRUE(bus.try_map(tzpc_base, pc.registers()));
    ASSERT_TRUE(bus.try_map(0x0900'0000, device(uart, 0x1000, "uart")));
  }
};

struct change_log {
  unsigned calls = 0;
  unsigned last_bank = 99;
  std::uint32_t last_status = 0;
  void operator()(unsigned bank, std::uint32_t status) noexcept {
    ++calls;
    last_bank = bank;
    last_status = status;
  }
};

} // namespace

TEST_F(tzpc_fixture, ResetState) {
  EXPECT_EQ(ok(drv.try_secure_ram_size()), 0x20'0000u); // 0x200 units of 4 KiB
  EXPECT_EQ(ok(drv.try_decprot_status(0)), 0u);
  EXPECT_EQ(ok(drv.try_cell_id()), 0xb105'f00du);
}

TEST_F(tzpc_fixture, SetAndClearBits) {
  ASSERT_TRUE(drv.try_set_non_secure(5));
  ASSERT_TRUE(drv.try_set_non_secure(40));
  EXPECT_TRUE(ok(drv.try_is_non_secure(5)));
  EXPECT_EQ(ok(drv.try_decprot_status(0)), 1u << 5);
  EXPECT_EQ(ok(drv.try_decprot_status(1)), 1u << 8);
  ASSERT_TRUE(drv.try_set_secure(5));
  EXPECT_FALSE(ok(drv.try_is_non_secure(5)));
  ASSERT_TRUE(drv.try_set_decprot_mask(2, 0xf0));
  EXPECT_EQ(ok(pc.try_decprot(2)), 0xf0u);
  ASSERT_TRUE(drv.try_clear_decprot_mask(2, 0x30));
  EXPECT_EQ(ok(pc.try_decprot(2)), 0xc0u);
  // Set/clear registers read as zero.
  EXPECT_EQ(bus.read(tzpc_base + 0x804, 4).value, 0u);
  EXPECT_EQ(bus.read(tzpc_base + 0x808, 4).value, 0u);
}

TEST_F(tzpc_fixture, StatusIsReadOnly) {
  EXPECT_EQ(bus.write(tzpc_base + 0x800, 4, 0xffff'ffff, security_state::secure, 0), bus_status::ok);
  EXPECT_EQ(ok(drv.try_decprot_status(0)), 0u);
}

TEST_F(tzpc_fixture, Validation) {
  EXPECT_EQ(drv.try_set_non_secure(96).error(), error::out_of_range);
  EXPECT_EQ(drv.try_decprot_status(3).error(), error::out_of_range);
  EXPECT_EQ(drv.try_set_secure_ram_size(0x1800 + 1).error(), error::invalid_argument);
  EXPECT_EQ(drv.try_set_secure_ram_size(std::uint64_t{0x400} << 12).error(), error::invalid_argument);
  ASSERT_TRUE(drv.try_set_secure_ram_size(0x3f'f000));
  EXPECT_EQ(pc.secure_ram_size(), 0x3f'f000u);
  EXPECT_EQ(pc.try_map_peripheral(96, 0, 1).error(), error::out_of_range);
  EXPECT_EQ(pc.try_map_peripheral(1, 0, 0).error(), error::invalid_argument);
}

TEST_F(tzpc_fixture, ChangeHook) {
  const test_cell<change_log> log{};
  pc.set_change_hook(*log);
  ASSERT_TRUE(drv.try_set_non_secure(33));
  EXPECT_EQ(log->calls, 1u);
  EXPECT_EQ(log->last_bank, 1u);
  EXPECT_EQ(log->last_status, 2u);
  ASSERT_TRUE(drv.try_set_non_secure(33)); // no change, no call
  EXPECT_EQ(log->calls, 1u);
  pc.reset();
  EXPECT_EQ(log->calls, 1u + 3u); // one notification per bank after reset
  EXPECT_EQ(ok(drv.try_decprot_status(1)), 0u);
}

TEST_F(tzpc_fixture, FilterEnforcesProtection) {
  ASSERT_TRUE(pc.try_map_peripheral(5, 0x0900'0000, 0x1000));
  ASSERT_TRUE(pc.attach(bus));
  EXPECT_EQ(bus.read(0x0900'0000, 4, security_state::non_secure, 0).status, bus_status::denied);
  EXPECT_EQ(bus.read(0x0900'0000, 4, security_state::secure, 0).status, bus_status::ok);
  ASSERT_TRUE(drv.try_set_non_secure(5));
  EXPECT_EQ(bus.read(0x0900'0000, 4, security_state::non_secure, 0).status, bus_status::ok);
  // The TZPC's own page is not a mapped peripheral, but its registers stay secure-only.
  EXPECT_EQ(bus.write(tzpc_base + 0x804, 4, 1, security_state::non_secure, 0), bus_status::denied);
}

TEST(BusIoSpace, MapsStatusesToErrors) {
  const test_cell<test_bus> b{};
  const test_cell<bus_io_space<test_bus>> port{*b};
  structo::io_space_ref<structo::device_io_space> r(*port);
  using addr = structo::io_address<std::uint32_t, structo::device_io_space>;
  EXPECT_EQ(r.read(addr{0x1234}).error(), error::not_found);
  tzpc pc;
  ASSERT_TRUE(b->try_map(0x1000, pc.registers()));
  port->set_initiator(security_state::non_secure, 0);
  EXPECT_EQ(r.read(addr{0x1000}).error(), error::permission_denied);
}
