// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"
#include <gtest/gtest.h>
#include <structo/arch/arm/uart_pl011.hpp>
#include <structo/sim/blocks/pl011.hpp>
#include <structo/sim/bus.hpp>
#include <structo/sim/bus_io_space.hpp>

using namespace structo::sim;
namespace arm = structo::arch::arm;
namespace pl = structo::arch::arm::pl011_regs;

namespace {

constexpr std::uint64_t base = 0x0900'0000;
using test_bus = bus<4, 2>;

template <typename T> T ok(reloco::result<T> r) {
  EXPECT_TRUE(r.has_value());
  return r ? *r : T{};
}

struct sink {
  std::string text;
  void operator()(std::uint8_t b) { text.push_back(static_cast<char>(b)); }
};

struct irq_probe {
  bool level = false;
  void operator()(bool l) noexcept { level = l; }
};

struct pl011_fixture : ::testing::Test {
  const test_cell<pl011> uart{};
  const test_cell<sink> out{};
  const test_cell<irq_probe> irq{};
  const test_cell<test_bus> fabric{};
  bus_io_space<test_bus> port{*fabric, security_state::non_secure, 0};
  structo::io_space_ref<structo::device_io_space> regs{port};
  arm::pl011_uart drv{regs, base};

  void SetUp() override {
    ASSERT_TRUE(fabric->try_map(base, uart->registers("uart0")));
    uart->set_tx_sink(*out);
    uart->irq().connect(*irq);
    drv.set_clock_hz(24'000'000);
  }
  std::uint32_t rd(std::uint32_t off) {
    auto r = fabric->read(base + off, 4, security_state::non_secure);
    EXPECT_EQ(r.status, bus_status::ok);
    return static_cast<std::uint32_t>(r.value);
  }
  void wr(std::uint32_t off, std::uint32_t v) {
    EXPECT_EQ(fabric->write(base + off, 4, v, security_state::non_secure), bus_status::ok);
  }
  void enable() { ASSERT_TRUE(drv.configure(structo::hw::uart_config{})); }
};

} // namespace

TEST_F(pl011_fixture, ResetStateAndIds) {
  EXPECT_EQ(rd(pl::cr), 0x300u);
  EXPECT_EQ(rd(pl::fr), pl::fr_rxfe | pl::fr_txfe);
  EXPECT_EQ(rd(pl::ris), pl::int_tx);
  EXPECT_EQ(rd(pl::periph_id0), 0x11u);
  EXPECT_EQ(rd(pl::cell_id0), 0x0du);
  EXPECT_EQ(rd(pl::cell_id0 + 12), 0xb1u);
}

TEST_F(pl011_fixture, ConfigureSetsBaud) {
  structo::hw::uart_config c;
  c.baud_rate = 115200;
  ASSERT_TRUE(drv.configure(c));
  EXPECT_NEAR(static_cast<double>(uart->baud_rate()), 115200.0, 115200.0 * 0.01);
  EXPECT_TRUE(uart->frame().fifo_enabled);
  EXPECT_EQ(uart->frame().data_bits, 8u);
}

TEST_F(pl011_fixture, TransmitReachesSink) {
  enable();
  for (char ch : {'h', 'i'})
    ASSERT_TRUE(drv.try_put_byte(static_cast<std::uint8_t>(ch)));
  EXPECT_EQ(out->text, "hi");
  EXPECT_EQ(uart->tx_total(), 2u);
}

TEST_F(pl011_fixture, TxHeldWhileDisabled) {
  wr(pl::lcr_h, pl::lcr_h_fen);
  wr(pl::dr, 'a');
  EXPECT_TRUE(out->text.empty());
  EXPECT_EQ(uart->tx_pending(), 1u);
  wr(pl::cr, pl::cr_uarten | pl::cr_txe);
  EXPECT_EQ(out->text, "a");
}

TEST_F(pl011_fixture, TxFifoFullFlag) {
  uart->set_tx_instant(false);
  enable();
  for (int i = 0; i < 16; ++i)
    ASSERT_TRUE(drv.try_put_byte('x'));
  EXPECT_FALSE(ok(drv.tx_ready()));
  EXPECT_FALSE(drv.try_put_byte('y'));
  EXPECT_EQ(uart->tx_drain(4), 4u);
  EXPECT_TRUE(ok(drv.tx_ready()));
  EXPECT_EQ(out->text.size(), 4u);
}

TEST_F(pl011_fixture, ReceiveThroughDriver) {
  enable();
  EXPECT_FALSE(ok(drv.rx_ready()));
  EXPECT_EQ(uart->rx_push("ok"), 2u);
  EXPECT_TRUE(ok(drv.rx_ready()));
  EXPECT_EQ(ok(drv.try_get_byte()), 'o');
  EXPECT_EQ(ok(drv.try_get_byte()), 'k');
  EXPECT_FALSE(drv.try_get_byte());
}

TEST_F(pl011_fixture, RxDroppedWhenDisabled) {
  EXPECT_FALSE(uart->rx_push('a'));
  EXPECT_EQ(uart->rx_pending(), 0u);
}

TEST_F(pl011_fixture, ErrorFlagsAndRsr) {
  enable();
  ASSERT_TRUE(uart->rx_push('z', pl::dr_fe | pl::dr_pe));
  const std::uint32_t v = rd(pl::dr);
  EXPECT_EQ(v & 0xffu, static_cast<std::uint32_t>('z'));
  EXPECT_EQ(v & (pl::dr_fe | pl::dr_pe | pl::dr_be), pl::dr_fe | pl::dr_pe);
  EXPECT_EQ(rd(pl::rsr_ecr), 0x3u);
  wr(pl::rsr_ecr, 0);
  EXPECT_EQ(rd(pl::rsr_ecr), 0u);
  EXPECT_EQ(rd(pl::ris) & (pl::int_fe | pl::int_pe), pl::int_fe | pl::int_pe);
}

TEST_F(pl011_fixture, OverrunDropsByteAndRaisesOe) {
  enable();
  for (int i = 0; i < 16; ++i)
    ASSERT_TRUE(uart->rx_push('a'));
  EXPECT_TRUE((rd(pl::fr) & pl::fr_rxff) != 0);
  EXPECT_FALSE(uart->rx_push('b'));
  EXPECT_EQ(rd(pl::ris) & pl::int_oe, pl::int_oe);
  EXPECT_EQ(rd(pl::rsr_ecr) & 8u, 8u);
}

TEST_F(pl011_fixture, RxInterruptAtTrigger) {
  enable();
  wr(pl::imsc, pl::int_rx);
  wr(pl::ifls, 0); // RX at 1/8 = 2 bytes
  uart->rx_push('a');
  EXPECT_FALSE(irq->level);
  uart->rx_push('b');
  EXPECT_TRUE(irq->level);
  EXPECT_EQ(rd(pl::mis), pl::int_rx);
  (void)rd(pl::dr);
  EXPECT_FALSE(irq->level); // level dropped below trigger
}

TEST_F(pl011_fixture, TxInterruptAndIcr) {
  enable();
  EXPECT_EQ(rd(pl::ris) & pl::int_tx, pl::int_tx);
  wr(pl::imsc, pl::int_tx);
  EXPECT_TRUE(irq->level);
  wr(pl::icr, pl::int_tx);
  EXPECT_FALSE(irq->level);
  EXPECT_EQ(rd(pl::ris) & pl::int_tx, 0u);
}

TEST_F(pl011_fixture, ReceiveTimeout) {
  enable();
  wr(pl::imsc, pl::int_rt);
  uart->rx_idle(); // empty FIFO: nothing
  EXPECT_FALSE(irq->level);
  uart->rx_push('a');
  uart->rx_idle();
  EXPECT_TRUE(irq->level);
  (void)rd(pl::dr);
  EXPECT_FALSE(irq->level);
}

TEST_F(pl011_fixture, Loopback) {
  enable();
  wr(pl::cr, pl::cr_uarten | pl::cr_txe | pl::cr_rxe | pl::cr_lbe);
  ASSERT_TRUE(drv.try_put_byte('q'));
  EXPECT_TRUE(out->text.empty());
  EXPECT_EQ(ok(drv.try_get_byte()), 'q');
}

TEST_F(pl011_fixture, ModemInputs) {
  enable();
  wr(pl::imsc, pl::int_cts);
  uart->set_modem_inputs(pl::fr_cts);
  EXPECT_TRUE(irq->level);
  EXPECT_EQ(rd(pl::fr) & pl::fr_cts, pl::fr_cts);
  wr(pl::icr, pl::int_cts);
  EXPECT_FALSE(irq->level);
}

TEST_F(pl011_fixture, ResetRestoresState) {
  enable();
  uart->rx_push('a');
  uart->reset();
  EXPECT_EQ(uart->rx_pending(), 0u);
  EXPECT_EQ(rd(pl::cr), 0x300u);
}
