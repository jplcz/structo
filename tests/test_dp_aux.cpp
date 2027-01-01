// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The AUX channel of DisplayPort (display/dp_aux.hpp), against the model of a monitor that is not always ready.

#include "dp_monitor.hpp"

#include <structo/display/dp_aux.hpp>

#include <gtest/gtest.h>

#include <initializer_list>

namespace {

using namespace structo::display;
using structo_test::dp_monitor;

/** Whether @p bytes are @p want. */
bool same(reloco::span<const std::byte> bytes, std::initializer_list<unsigned> want) {
  std::size_t i = 0;
  for (const unsigned v : want) {
    if (i >= bytes.size() || std::to_integer<unsigned>(bytes[i]) != v)
      return false;
    ++i;
  }
  return i == bytes.size();
}

/** The reply that only has @p code. */
aux_step answer(aux_message &m, unsigned code) {
  const reloco::array<std::byte, 1> reply{{static_cast<std::byte>(code)}};
  return m.reply(reply.as_span());
}

/** A monitor whose registers and EDID have a pattern. */
dp_monitor filled() {
  dp_monitor out;
  for (std::size_t i = 0; i < 0x40; ++i)
    out.set(0x300 + i, static_cast<unsigned>(i + 1));
  for (std::size_t i = 0; i < out.edid.size(); ++i)
    out.edid[i] = static_cast<std::byte>(i * 7 + i / 128);
  return out;
}

TEST(DpAuxTest, RequestsHaveTheBytesOfTheStandard) {
  const aux_message read = aux_message::read(0x12345, 16);
  EXPECT_TRUE(same(read.request(), {0x91, 0x23, 0x45, 15}));
  const reloco::array<std::byte, 2> data{{std::byte{0xAA}, std::byte{0xBB}}};
  const aux_message write = aux_message::write(0x100, data.as_span());
  EXPECT_TRUE(same(write.request(), {0x80, 1, 0, 1, 0xAA, 0xBB}));
  const aux_message i2c = aux_message::i2c_write(0x50, data.as_span().first(1));
  EXPECT_TRUE(same(i2c.request(), {0x40, 0, 0x50, 0, 0xAA}));
  const aux_message i2c_read = aux_message::i2c_read(0x50, 16);
  EXPECT_TRUE(same(i2c_read.request(), {0x50, 0, 0x50, 15}));
  const aux_message stop = aux_message::i2c_stop(0x50);
  EXPECT_TRUE(same(stop.request(), {0x10, 0, 0x50}));
}

TEST(DpAuxTest, RepliesSayWhatIsNext) {
  aux_message m = aux_message::read(0, 2);
  EXPECT_EQ(answer(m, 0x20), aux_step::wait);
  EXPECT_EQ(m.no_reply(), aux_step::again);
  EXPECT_EQ(answer(m, 0x00), aux_step::wait) << "the bytes are missing";
  EXPECT_EQ(m.reply({}), aux_step::wait);
  const reloco::array<std::byte, 3> good{{std::byte{0}, std::byte{5}, std::byte{6}}};
  EXPECT_EQ(m.reply(good.as_span()), aux_step::done);
  EXPECT_TRUE(same(m.data(), {5, 6}));

  aux_message refused = aux_message::read(0, 1);
  EXPECT_EQ(answer(refused, 0x10), aux_step::failed);
  EXPECT_EQ(refused.why(), reloco::error::io_error);
  aux_message strange = aux_message::read(0, 1);
  EXPECT_EQ(answer(strange, 0x30), aux_step::failed);
  EXPECT_EQ(strange.why(), reloco::error::protocol_error);
  aux_message too_much = aux_message::read(0, 1);
  EXPECT_EQ(too_much.reply(good.as_span()), aux_step::wait) << "more bytes than asked for";
}

TEST(DpAuxTest, AWriteOnTheI2cBusIsNotRepeated) {
  const reloco::array<std::byte, 2> data{{std::byte{1}, std::byte{2}}};
  aux_message m = aux_message::i2c_write(0x50, data.as_span());
  EXPECT_EQ(answer(m, 0x80), aux_step::wait);
  EXPECT_TRUE(same(m.request(), {0x60, 0, 0x50})) << "only asks for the state";
  const reloco::array<std::byte, 2> one{{std::byte{0}, std::byte{1}}};
  EXPECT_EQ(m.reply(one.as_span()), aux_step::wait) << "has one of two";
  EXPECT_EQ(answer(m, 0), aux_step::done);
}

TEST(DpAuxTest, GivesUpAfterManyTries) {
  aux_message m = aux_message::read(0, 1);
  unsigned tries = 1;
  while (answer(m, 0x20) == aux_step::wait)
    ++tries;
  EXPECT_EQ(tries, aux_message::max_tries);
  EXPECT_EQ(m.why(), reloco::error::timed_out);
}

TEST(DpAuxTest, ReadsAndWritesMoreThanOneMessage) {
  dp_monitor monitor = filled();
  monitor.defers = 3;
  monitor.silent = 2;
  dp_aux<dp_monitor> aux(monitor);
  reloco::array<std::byte, 40> bytes{};
  ASSERT_TRUE(aux.read(0x300, bytes.as_span()));
  for (std::size_t i = 0; i < bytes.size(); ++i)
    EXPECT_EQ(std::to_integer<unsigned>(bytes[i]), i + 1);
  EXPECT_EQ(aux.port().requests, 3U + 3U + 2U);
  EXPECT_EQ(aux.port().waited_us, 1500U);

  ASSERT_TRUE(aux.write(0x400, bytes.as_span()));
  for (std::size_t i = 0; i < bytes.size(); ++i)
    EXPECT_EQ(aux.port().reg(0x400 + i), i + 1);
  ASSERT_TRUE(aux.write_byte(0x600, 1));
  EXPECT_EQ(aux.read_byte(0x600).value(), 1);
  EXPECT_EQ(aux.read_byte(0x800).error(), reloco::error::io_error);
}

TEST(DpAuxTest, ReadsAllBlocksOfAnEdid) {
  for (const std::size_t chunk : {std::size_t{16}, std::size_t{5}, std::size_t{1}}) {
    dp_monitor monitor = filled();
    monitor.i2c_chunk = chunk;
    monitor.i2c_defers = 4;
    monitor.partial_write = true;
    dp_aux<dp_monitor> aux(monitor);
    for (std::uint8_t number = 0; number < 4; ++number) {
      reloco::array<std::byte, 128> block{};
      ASSERT_TRUE(aux.read_edid(number, block.as_span()));
      for (std::size_t i = 0; i < 128; ++i)
        ASSERT_EQ(block[i], aux.port().edid[number * std::size_t{128} + i]) << "block " << unsigned{number};
      EXPECT_EQ(aux.port().stops, number + 1U);
    }
    EXPECT_GE(aux.port().status_requests, 1U);
  }
}

TEST(DpAuxTest, AnOldMonitorHasNoSegments) {
  dp_monitor monitor = filled();
  monitor.segments = false;
  dp_aux<dp_monitor> aux(monitor);
  reloco::array<std::byte, 128> block{};
  EXPECT_TRUE(aux.read_edid(1, block.as_span()));
  EXPECT_EQ(aux.read_edid(2, block.as_span()).error(), reloco::error::io_error);
  EXPECT_EQ(aux.port().stops, 2U) << "the bus is free again";
  EXPECT_EQ(aux.read_edid(0, block.as_span().first(64)).error(), reloco::error::invalid_argument);
}

TEST(DpAuxTest, NoMonitorIsATimeout) {
  dp_monitor monitor;
  monitor.plugged = false;
  dp_aux<dp_monitor> aux(monitor);
  EXPECT_EQ(aux.read_byte(0).error(), reloco::error::timed_out);
  EXPECT_EQ(aux.port().requests, unsigned{aux_message::max_tries});
}

} // namespace
