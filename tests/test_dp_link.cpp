// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The link of DisplayPort (display/dp_link.hpp), trained with the model of a monitor behind good and bad cables.

#include "dp_monitor.hpp"

#include <structo/display/dp_link.hpp>

#include <gtest/gtest.h>

namespace {

using namespace structo::display;
using structo_test::dp_monitor;
using link = dp_link<dp_monitor>;

/** A monitor of DisplayPort 1.4 with four lanes of 8.1 Gbit/s. */
dp_monitor good_monitor() {
  dp_monitor out;
  out.set(0, 0x12);
  out.set(1, 20);
  out.set(2, 0xC4);
  out.set(3, 0x81);
  out.set(14, 0x80);
  out.set(0x200, 1);
  for (std::size_t i = 0; i < 16; ++i)
    out.extended[i] = out.registers[i];
  out.extended[0] = std::byte{0x14};
  out.extended[1] = std::byte{30};
  return out;
}

/** A monitor of DisplayPort 1.1 with two lanes of 2.7 Gbit/s. */
dp_monitor old_monitor() {
  dp_monitor out;
  out.set(0, 0x11);
  out.set(1, 10);
  out.set(2, 2);
  out.set(14, 1);
  return out;
}

TEST(DpLinkTest, ReadsWhatTheMonitorCanDo) {
  dp_monitor monitor = good_monitor();
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  EXPECT_EQ(l.capabilities().revision, 0x14);
  EXPECT_EQ(l.capabilities().max_rate, 30);
  EXPECT_EQ(l.capabilities().max_lanes, 4);
  EXPECT_TRUE(l.capabilities().tps3);
  EXPECT_TRUE(l.capabilities().tps4);
  EXPECT_TRUE(l.capabilities().enhanced_framing);
  EXPECT_TRUE(l.capabilities().spread);
  EXPECT_FALSE(l.capabilities().branch);
  EXPECT_EQ(l.aux().port().reg(0x600), 1U) << "is awake";
}

TEST(DpLinkTest, AGoodCableGetsTheFastestLink) {
  dp_monitor monitor = good_monitor();
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  const auto got = l.train();
  ASSERT_TRUE(got);
  EXPECT_EQ(got->rate, 30);
  EXPECT_EQ(got->lanes, 4);
  const dp_monitor &m = l.aux().port();
  EXPECT_EQ(m.links, 1U);
  EXPECT_EQ(m.reg(0x100), 30U);
  EXPECT_EQ(m.reg(0x101), 0x84U);
  EXPECT_EQ(m.reg(0x102), 0U) << "the pattern has ended";
  EXPECT_EQ(m.reg(0x107), 0U);
  EXPECT_EQ(m.pattern, 0U);
  EXPECT_EQ(l.current().rate, 30);
}

TEST(DpLinkTest, RaisesTheLevelsOfEachLane) {
  dp_monitor monitor = good_monitor();
  monitor.lanes[0] = {2, 1, 30};
  monitor.lanes[1] = {0, 3, 30};
  monitor.lanes[3] = {3, 0, 30};
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  ASSERT_TRUE(l.train());
  const dp_monitor &m = l.aux().port();
  EXPECT_EQ(m.links, 1U);
  EXPECT_EQ(m.reg(0x103), 2U | 1U << 3U | 0x20U) << "no more pre-emphasis is possible with this swing";
  EXPECT_EQ(m.reg(0x104), 3U << 3U | 0x20U);
  EXPECT_EQ(m.reg(0x105), 0U);
  EXPECT_EQ(m.reg(0x106), 3U | 4U | 0x20U);
}

TEST(DpLinkTest, ABadCableGetsASlowerLink) {
  dp_monitor monitor = good_monitor();
  for (std::size_t i = 0; i < 4; ++i)
    monitor.lanes[i].max_rate = 10;
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  const auto got = l.train();
  ASSERT_TRUE(got);
  EXPECT_EQ(got->rate, 10);
  EXPECT_EQ(got->lanes, 4);
  EXPECT_EQ(l.aux().port().links, 3U);
}

TEST(DpLinkTest, ABrokenLaneHalvesTheLink) {
  dp_monitor monitor = good_monitor();
  monitor.lanes[2].max_rate = 0;
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  const auto got = l.train();
  ASSERT_TRUE(got);
  EXPECT_EQ(got->rate, 30);
  EXPECT_EQ(got->lanes, 2);
}

TEST(DpLinkTest, FailsIfNothingWorks) {
  dp_monitor monitor = good_monitor();
  monitor.align = false;
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  EXPECT_EQ(l.train().error(), reloco::error::unsupported_operation);
  EXPECT_EQ(l.aux().port().links, 12U) << "four rates, with four, two and one lanes";
  EXPECT_EQ(l.current().rate, 0);
  EXPECT_EQ(l.aux().port().reg(0x102), 0U);
  l.aux().port().plugged = false;
  EXPECT_EQ(l.train().error(), reloco::error::timed_out) << "unplugged meanwhile";
}

TEST(DpLinkTest, KeepsToTheLimitsOfTheSource) {
  dp_monitor monitor = good_monitor();
  monitor.lanes[0] = {3, 0, 30};
  dp_source source;
  source.max_rate = 20;
  source.max_lanes = 2;
  source.max_swing = 2;
  link l(monitor, source);
  ASSERT_TRUE(l.connect());
  EXPECT_EQ(l.best().rate, 20);
  EXPECT_EQ(l.train().error(), reloco::error::unsupported_operation) << "this lane needs more swing";
  EXPECT_EQ(l.aux().port().swing[0], 2);
  l.aux().port().lanes[0] = {2, 0, 30};
  const auto got = l.train();
  ASSERT_TRUE(got);
  EXPECT_EQ(got->lanes, 2);
  EXPECT_EQ(l.train({6, 1, false}).value().lanes, 1);
  EXPECT_EQ(l.current().rate, 6);
}

TEST(DpLinkTest, AnOldMonitorGetsItsTime) {
  dp_monitor monitor = old_monitor();
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  const std::uint32_t before = l.aux().port().waited_us;
  const auto got = l.train();
  ASSERT_TRUE(got);
  EXPECT_EQ(got->rate, 10);
  EXPECT_EQ(got->lanes, 2);
  EXPECT_EQ(l.aux().port().waited_us - before, 8000U) << "4 ms for each half";
  EXPECT_EQ(l.aux().port().reg(0x101), 2U) << "no enhanced framing";
}

TEST(DpLinkTest, WhatIsNoMonitorIsRefused) {
  dp_monitor monitor; // all registers are 0
  link l(monitor, {});
  EXPECT_EQ(l.connect().error(), reloco::error::protocol_error);
  l.aux().port().plugged = false;
  EXPECT_EQ(l.connect().error(), reloco::error::timed_out);
}

TEST(DpLinkTest, NoticesThatTheLinkIsLost) {
  dp_monitor monitor = good_monitor();
  link l(monitor, {});
  ASSERT_TRUE(l.connect());
  EXPECT_FALSE(l.check().value().link_good) << "was never trained";
  ASSERT_TRUE(l.train());
  const auto fine = l.check();
  ASSERT_TRUE(fine);
  EXPECT_TRUE(fine->link_good);
  EXPECT_EQ(fine->monitors, 1);
  EXPECT_EQ(fine->reasons, 0);

  l.aux().port().set(0x201, 2);
  l.aux().port().lanes[1].swing = 1; // the cable was moved
  const auto bad = l.check();
  ASSERT_TRUE(bad);
  EXPECT_FALSE(bad->link_good);
  EXPECT_EQ(bad->reasons, 2);
  EXPECT_EQ(l.aux().port().reg(0x201), 0U) << "was cleared";
  ASSERT_TRUE(l.train());
  EXPECT_TRUE(l.check().value().link_good);
  ASSERT_TRUE(l.power(false));
  EXPECT_EQ(l.aux().port().reg(0x600), 2U);
  EXPECT_FALSE(l.check().value().link_good);
}

TEST(DpLinkTest, KnowsWhatFitsThrough) {
  const dp_mode four{20, 4, false};
  EXPECT_TRUE(four.carries(594'000, 24)) << "3840x2160 at 60 Hz";
  EXPECT_FALSE(four.carries(594'000, 30));
  const dp_mode slow{6, 1, false};
  EXPECT_TRUE(slow.carries(54'000, 24));
  EXPECT_FALSE(slow.carries(54'001, 24));
  const dp_mode spread{6, 1, true};
  EXPECT_FALSE(spread.carries(54'000, 24));
  EXPECT_TRUE(spread.carries(53'600, 24));
  EXPECT_FALSE(four.carries(0xFFFFFFFFU, 24));
  EXPECT_FALSE(dp_mode{}.carries(1, 24));
  EXPECT_EQ(four.max_pixel_khz(24), 720'000U);
  EXPECT_EQ(slow.max_pixel_khz(24), 54'000U);
  EXPECT_EQ(slow.max_pixel_khz(0), 0U);
  EXPECT_EQ(dp_mode{}.max_pixel_khz(24), 0U);
}

TEST(DpLinkTest, ComputesTheNumbersOfTheStream) {
  const auto mode = all_modes::cta(16);
  ASSERT_TRUE(mode);
  picture_format format;
  const auto s = stream_for(*mode, {10, 2, false}, format);
  ASSERT_TRUE(s);
  EXPECT_EQ(s->n, 32'768U);
  EXPECT_EQ(s->m, 18'022U) << "148.5 / 270";
  EXPECT_EQ(s->h_total, 2200);
  EXPECT_EQ(s->v_total, 1125);
  EXPECT_EQ(s->h_start, 44 + 148);
  EXPECT_EQ(s->v_start, 5 + 36);
  EXPECT_EQ(s->h_sync, 44);
  EXPECT_EQ(s->v_sync, 5);
  EXPECT_EQ(s->width, 1920);
  EXPECT_EQ(s->height, 1080);
  EXPECT_EQ(s->misc0, 0x20);
  EXPECT_EQ(s->misc1, 0);
  EXPECT_EQ(stream_for(safe_mode(), {6, 1, false}, format)->h_sync, 0x8000U | 96U) << "a negative pulse";
  EXPECT_FALSE(stream_for(*mode, {}, format));
  EXPECT_FALSE(stream_for(*all_modes::cta(5), {10, 2, false}, format));

  format.range = color_range::limited;
  EXPECT_EQ(stream_for(*mode, {10, 2, false}, format)->misc0, 0x28);
  format.encoding = pixel_encoding::ycbcr422;
  EXPECT_EQ(stream_for(*mode, {10, 2, false}, format)->misc0, 0x3A) << "BT.709";
  EXPECT_EQ(stream_for(safe_mode(), {10, 2, false}, format)->misc0, 0x2A) << "BT.601";
  format.encoding = pixel_encoding::ycbcr444;
  format.bits_per_color = 10;
  EXPECT_EQ(stream_for(*mode, {10, 2, false}, format)->misc0, 0x5C);
  format.space = color_space::bt2020;
  EXPECT_EQ(stream_for(*mode, {10, 2, false}, format)->misc1, 0x40) << "is in the VSC packet";
}

} // namespace
