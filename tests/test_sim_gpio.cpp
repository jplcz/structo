// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <structo/sim/blocks/gpio_pl061.hpp>
#include <structo/sim/bus.hpp>

using namespace structo::sim;
namespace gp = structo::arch::arm::pl061_regs;

namespace {

constexpr std::uint64_t base = 0x0903'0000;

struct out_probe {
  std::uint8_t levels = 0;
  std::uint8_t changed = 0;
  unsigned calls = 0;
};
void out_sink(void *ctx, std::uint8_t levels, std::uint8_t changed) noexcept {
  auto *p = static_cast<out_probe *>(ctx);
  p->levels = levels;
  p->changed = changed;
  ++p->calls;
}
struct irq_probe {
  bool level = false;
};
void irq_sink(void *ctx, bool level) noexcept { static_cast<irq_probe *>(ctx)->level = level; }

struct gpio_fixture : ::testing::Test {
  gpio_pl061 gpio;
  out_probe out;
  irq_probe irq;
  bus<4, 2> fabric;

  void SetUp() override {
    ASSERT_TRUE(fabric.try_map(base, gpio.registers("gpio0")));
    gpio.set_output_sink(&out_sink, &out);
    gpio.irq().connect(&irq_sink, &irq);
  }
  std::uint32_t rd(std::uint32_t off) {
    auto r = fabric.read(base + off, 4, security_state::non_secure);
    EXPECT_EQ(r.status, bus_status::ok);
    return static_cast<std::uint32_t>(r.value);
  }
  void wr(std::uint32_t off, std::uint32_t v) {
    EXPECT_EQ(fabric.write(base + off, 4, v, security_state::non_secure), bus_status::ok);
  }
};

} // namespace

TEST_F(gpio_fixture, ResetAndIds) {
  EXPECT_EQ(rd(gp::dir), 0u);
  EXPECT_EQ(rd(gp::data_offset(0xff)), 0u);
  EXPECT_EQ(rd(gp::periph_id0), 0x61u);
  EXPECT_EQ(rd(gp::cell_id0 + 12), 0xb1u);
}

TEST_F(gpio_fixture, InputsReadThroughMask) {
  gpio.set_input(1, true);
  gpio.set_input(4, true);
  EXPECT_EQ(rd(gp::data_offset(0xff)), 0x12u);
  EXPECT_EQ(rd(gp::data_offset(0x10)), 0x10u);
  EXPECT_EQ(rd(gp::data_offset(0x01)), 0u);
  EXPECT_FALSE(gpio.set_input(8, true));
}

TEST_F(gpio_fixture, MaskedOutputWrites) {
  wr(gp::dir, 0x0f);
  wr(gp::data_offset(0x0f), 0xff); // only the masked pins change
  EXPECT_EQ(gpio.pins(), 0x0f);
  wr(gp::data_offset(0x03), 0x00);
  EXPECT_EQ(gpio.pins(), 0x0c);
  EXPECT_EQ(out.levels, 0x0c);
  EXPECT_EQ(out.changed, 0x03);
}

TEST_F(gpio_fixture, InputIgnoresDataWrite) {
  wr(gp::data_offset(0xff), 0xff);
  EXPECT_EQ(gpio.pins(), 0u);
  wr(gp::dir, 0x01); // the latch becomes visible once the pin is an output
  EXPECT_EQ(gpio.pins(), 0x01);
}

TEST_F(gpio_fixture, RisingEdgeInterrupt) {
  wr(gp::iev, 0x01);
  wr(gp::ie, 0x01);
  gpio.set_input(0, true);
  EXPECT_TRUE(irq.level);
  EXPECT_EQ(rd(gp::ris), 1u);
  EXPECT_EQ(rd(gp::mis), 1u);
  gpio.set_input(0, false); // falling edge ignored, latch stays
  EXPECT_TRUE(irq.level);
  wr(gp::ic, 1);
  EXPECT_FALSE(irq.level);
  EXPECT_EQ(rd(gp::ris), 0u);
}

TEST_F(gpio_fixture, FallingAndBothEdges) {
  wr(gp::ibe, 0x02);
  wr(gp::ie, 0x06);
  gpio.set_input(1, true);
  EXPECT_EQ(rd(gp::ris), 0x02u);
  wr(gp::ic, 0xff);
  gpio.set_input(1, false);
  EXPECT_EQ(rd(gp::ris), 0x02u);
  wr(gp::ic, 0xff);
  gpio.set_input(2, true); // pin 2: iev=0 => falling only
  EXPECT_EQ(rd(gp::ris), 0u);
  gpio.set_input(2, false);
  EXPECT_EQ(rd(gp::ris), 0x04u);
}

TEST_F(gpio_fixture, LevelInterruptFollowsPin) {
  wr(gp::is, 0x08);
  wr(gp::iev, 0x08);
  wr(gp::ie, 0x08);
  EXPECT_FALSE(irq.level);
  gpio.set_input(3, true);
  EXPECT_TRUE(irq.level);
  wr(gp::ic, 0x08); // IC does not clear level interrupts
  EXPECT_TRUE(irq.level);
  gpio.set_input(3, false);
  EXPECT_FALSE(irq.level);
}

TEST_F(gpio_fixture, MaskHidesInterrupt) {
  wr(gp::iev, 0x01);
  gpio.set_input(0, true);
  EXPECT_EQ(rd(gp::ris), 1u);
  EXPECT_EQ(rd(gp::mis), 0u);
  EXPECT_FALSE(irq.level);
  wr(gp::ie, 1);
  EXPECT_TRUE(irq.level);
}

TEST_F(gpio_fixture, OutputLoopbackTriggersOwnEdge) {
  wr(gp::iev, 0x01);
  wr(gp::ie, 0x01);
  wr(gp::dir, 0x01);
  wr(gp::data_offset(0x01), 1);
  EXPECT_TRUE(irq.level);
}

TEST_F(gpio_fixture, AltFunctionAndReset) {
  wr(gp::afsel, 0x30);
  EXPECT_EQ(gpio.alt_function(), 0x30);
  wr(gp::dir, 0xff);
  gpio.reset();
  EXPECT_EQ(gpio.alt_function(), 0);
  EXPECT_EQ(rd(gp::dir), 0u);
}

TEST_F(gpio_fixture, BadDataAccess) {
  EXPECT_EQ(fabric.write(base + 2, 4, 0, security_state::non_secure), bus_status::bad_access);
}
