// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The hot-plug wire and the choice of a mode (display/display_connector.hpp), with monitors of edid_writer.hpp.

#include "dp_monitor.hpp"

#include <structo/display/display_connector.hpp>
#include <structo/display/edid_writer.hpp>

#include <gtest/gtest.h>

#include <reloco/array.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace {

using namespace structo::display;
using event = hot_plug_event;

TEST(HotPlugTest, APlugMustSit) {
  hot_plug h(hot_plug_times::display_port());
  EXPECT_FALSE(h.wait_us(0));
  EXPECT_FALSE(h.update(false, 5));
  EXPECT_FALSE(h.update(true, 1000));
  EXPECT_EQ(h.wait_us(1000).value(), 100'000U);
  EXPECT_FALSE(h.update(false, 30'000)) << "the pins bounce";
  EXPECT_FALSE(h.update(true, 31'000));
  EXPECT_EQ(h.wait_us(81'000).value(), 50'000U);
  EXPECT_FALSE(h.update(true, 130'999));
  EXPECT_FALSE(h.connected());
  EXPECT_EQ(h.update(true, 131'000), event::plugged);
  EXPECT_TRUE(h.connected());
  EXPECT_FALSE(h.wait_us(131'000));
  EXPECT_FALSE(h.update(true, 500'000)) << "only once";
}

/** A wire that has been high for long enough at 200000. */
hot_plug plugged(const hot_plug_times &times, std::uint32_t start = 0) {
  hot_plug h(times);
  EXPECT_FALSE(h.update(true, start));
  EXPECT_EQ(h.update(true, start + 200'000), event::plugged);
  return h;
}

TEST(HotPlugTest, AShortPulseIsAWish) {
  hot_plug h = plugged(hot_plug_times::display_port());
  EXPECT_FALSE(h.update(false, 300'000));
  EXPECT_TRUE(h.connected());
  EXPECT_EQ(h.wait_us(300'500).value(), 1500U);
  EXPECT_EQ(h.update(true, 300'700), event::attention);
  EXPECT_FALSE(h.update(false, 400'000));
  EXPECT_FALSE(h.update(true, 400'100)) << "a spike";
  EXPECT_TRUE(h.connected());
}

TEST(HotPlugTest, ALongPulseIsAnotherMonitor) {
  hot_plug h = plugged(hot_plug_times::display_port());
  EXPECT_FALSE(h.update(false, 300'000));
  EXPECT_EQ(h.update(false, 302'000), event::unplugged);
  EXPECT_FALSE(h.connected());
  EXPECT_FALSE(h.update(true, 310'000));
  EXPECT_EQ(h.update(true, 410'000), event::plugged);

  EXPECT_FALSE(h.update(false, 500'000));
  EXPECT_EQ(h.update(true, 510'000), event::unplugged) << "was asked too late";
  EXPECT_EQ(h.update(true, 610'000), event::plugged);
}

TEST(HotPlugTest, HdmiHasNoWishes) {
  hot_plug h = plugged(hot_plug_times::hdmi());
  EXPECT_FALSE(h.update(false, 300'000));
  EXPECT_FALSE(h.update(true, 301'000));
  EXPECT_FALSE(h.update(false, 400'000));
  EXPECT_EQ(h.update(true, 500'000), event::unplugged) << "the EDID has changed";
  EXPECT_EQ(h.update(true, 600'000), event::plugged);
}

TEST(HotPlugTest, TheClockMayWrapAround) {
  hot_plug h = plugged(hot_plug_times::display_port(), 0xFFFFFFFFU - 100'000U);
  EXPECT_TRUE(h.connected());
  hot_plug late(hot_plug_times::display_port());
  EXPECT_FALSE(late.update(true, 0xFFFFFF00U));
  EXPECT_EQ(late.wait_us(0x100U).value(), 100'000U - 0x200U);
}

/** The EDID of a television: 1920x1080 is preferred, 3840x2160 at 60 Hz is possible, and the cable is fast. */
struct television {
  reloco::array<std::byte, 256> bytes{};
  unsigned reads = 0;
  unsigned bad_reads = 0;   ///< So many reads give a wrong bit first.
  bool answers = true;      ///< Or it has no EDID.
  bool second_block = true; ///< Or only the first can be read.

  explicit television(std::uint32_t max_tmds_khz, bool prefers_4k = false) {
    edid_info about;
    about.manufacturer = edid_text("TST");
    about.name = edid_text("Television");
    const reloco::array<video_timing, 2> modes{
        {all_modes::cta(prefers_4k ? 97 : 16).value(), all_modes::cta(4).value()}};
    EXPECT_TRUE(write_edid_base(bytes.as_span().first(128), about, modes.as_span(), 1));
    edid_cta_writer more(bytes.as_span().subspan(128));
    const reloco::array<std::uint8_t, 4> numbers{{16, 4, 97, 95}};
    EXPECT_TRUE(more.modes(numbers.as_span()));
    edid_hdmi hdmi;
    hdmi.hdmi = true;
    hdmi.physical_address = 0x1000;
    hdmi.max_tmds_khz = max_tmds_khz;
    hdmi.scdc = max_tmds_khz > 340'000;
    EXPECT_TRUE(more.hdmi(hdmi));
    more.finish(about);
  }

  reloco::result<void> read(std::uint8_t number, reloco::span<std::byte> out) {
    ++reads;
    if (!answers || number > 1 || (number == 1 && !second_block))
      return reloco::unexpected(reloco::error::io_error);
    for (std::size_t i = 0; i < 128 && i < out.size(); ++i)
      out[i] = bytes[number * std::size_t{128} + i];
    if (bad_reads != 0) {
      --bad_reads;
      out[40] ^= std::byte{1};
    }
    return {};
  }
};

/** What is chosen for @p tv by hardware that can do @p max_khz. */
display_choice choose(television &tv, std::uint32_t max_khz, const mode_wish &wish = {}) {
  reloco::array<std::byte, 128> block{};
  output_limits hardware;
  hardware.max_pixel_khz = max_khz;
  auto read = [&tv](std::uint8_t number, reloco::span<std::byte> out) { return tv.read(number, out); };
  auto limits = [&hardware](const edid_info &monitor) { return hdmi_limits(hardware, monitor, true); };
  return choose_display(read, limits, block.as_span(), wish);
}

TEST(ChooseDisplayTest, TakesWhatTheMonitorPrefers) {
  television tv(600'000);
  const display_choice c = choose(tv, 600'000);
  EXPECT_TRUE(c.has_edid);
  EXPECT_TRUE(c.from_edid);
  EXPECT_EQ(c.mode.vic, 16);
  EXPECT_TRUE(c.notes.preferred);
  EXPECT_TRUE(c.monitor.hdmi.hdmi);
  EXPECT_EQ(c.monitor.name.view(), "Television");
  EXPECT_EQ(tv.reads, 4U) << "two blocks, twice";
  EXPECT_EQ(choose(tv, 600'000, {3840, 2160, 60'000}).mode.vic, 97);
}

TEST(ChooseDisplayTest, TheLastBlockLimitsTheFirst) {
  television slow(300'000, true);
  const display_choice c = choose(slow, 600'000);
  EXPECT_EQ(c.mode.vic, 95) << "its cable is too slow for 60 Hz";
  television fast(600'000, true);
  EXPECT_EQ(choose(fast, 600'000).mode.vic, 97);
  EXPECT_EQ(choose(fast, 80'000).mode.vic, 4) << "and so is the hardware";
}

TEST(ChooseDisplayTest, ReadsAgainAfterAnError) {
  television tv(600'000);
  tv.bad_reads = 2;
  EXPECT_EQ(choose(tv, 600'000).mode.vic, 16);
  EXPECT_EQ(tv.reads, 6U);
}

TEST(ChooseDisplayTest, WithoutAnEdidThereIsStillAPicture) {
  television tv(600'000);
  tv.answers = false;
  const display_choice c = choose(tv, 600'000);
  EXPECT_FALSE(c.has_edid);
  EXPECT_FALSE(c.from_edid);
  EXPECT_TRUE(c.mode.same_signal(safe_mode()));
  tv.answers = true;
  tv.bad_reads = 100;
  EXPECT_FALSE(choose(tv, 600'000).has_edid);
  tv.bad_reads = 0;
  const display_choice none = choose(tv, 20'000);
  EXPECT_TRUE(none.has_edid);
  EXPECT_FALSE(none.from_edid) << "nothing is slow enough";
  tv.second_block = false;
  const display_choice half = choose(tv, 600'000);
  EXPECT_TRUE(half.from_edid);
  EXPECT_EQ(half.mode.vic, 16);
  EXPECT_FALSE(half.monitor.hdmi.hdmi);
}

TEST(ChooseDisplayTest, KnowsTheLimitsOfHdmi) {
  edid_info monitor;
  EXPECT_EQ(hdmi_limits({}, monitor).max_pixel_khz, 165'000U);
  monitor.hdmi.max_tmds_khz = 600'000;
  EXPECT_EQ(hdmi_limits({}, monitor, true).max_pixel_khz, 340'000U) << "has no registers for it";
  monitor.hdmi.scdc = true;
  EXPECT_EQ(hdmi_limits({}, monitor, true).max_pixel_khz, 600'000U);
  EXPECT_EQ(hdmi_limits({}, monitor).max_pixel_khz, 340'000U);
  output_limits slow;
  slow.max_pixel_khz = 74'250;
  EXPECT_EQ(hdmi_limits(slow, monitor).max_pixel_khz, 74'250U);
}

/** All parts for DisplayPort: the wire, the EDID over AUX, the link, the mode and the numbers of its stream. */
TEST(ChooseDisplayTest, BringsUpADisplayPortMonitor) {
  structo_test::dp_monitor monitor;
  const television tv(600'000, true);
  for (std::size_t i = 0; i < 256; ++i)
    monitor.edid[i] = tv.bytes[i];
  monitor.set(0, 0x12);
  monitor.set(1, 20);
  monitor.set(2, 0xC4);
  for (std::size_t i = 0; i < 4; ++i)
    monitor.lanes[i] = {1, 1, 10}; // a cable for 2.7 Gbit/s
  monitor.defers = 2;

  hot_plug h = plugged(hot_plug_times::display_port());
  ASSERT_TRUE(h.connected());
  dp_link<structo_test::dp_monitor> link(monitor, {});
  ASSERT_TRUE(link.connect());
  const auto got = link.train();
  ASSERT_TRUE(got);
  EXPECT_EQ(got->rate, 10);

  reloco::array<std::byte, 128> block{};
  auto read = [&link](std::uint8_t number, reloco::span<std::byte> out) { return link.aux().read_edid(number, out); };
  const std::uint32_t most = got->max_pixel_khz(24);
  auto limits = [most](const edid_info &) {
    output_limits out;
    out.max_pixel_khz = most;
    return out;
  };
  const display_choice c = choose_display(read, limits, block.as_span());
  EXPECT_TRUE(c.from_edid);
  EXPECT_EQ(c.mode.vic, 95) << "60 Hz needs 5.4 Gbit/s";
  const auto stream = stream_for(c.mode, *got, {});
  ASSERT_TRUE(stream);
  EXPECT_EQ(stream->width, 3840);
}

} // namespace
