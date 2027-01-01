// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// InfoFrames and the packets of DisplayPort (display/infoframe.hpp). The bytes were compared with those of Linux.

#include <structo/display/infoframe.hpp>

#include <gtest/gtest.h>

#include <reloco/array.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>

namespace {

using namespace structo::display;

/** Whether @p bytes begin with @p want and have only zeros after that. */
::testing::AssertionResult is(reloco::span<const std::byte> bytes, std::initializer_list<unsigned> want) {
  std::size_t i = 0;
  for (const unsigned v : want) {
    if (i >= bytes.size() || std::to_integer<unsigned>(bytes[i]) != v)
      return ::testing::AssertionFailure()
             << "byte " << i << " is " << std::to_integer<unsigned>(bytes[i]) << ", not " << v;
    ++i;
  }
  for (; i < bytes.size(); ++i)
    if (bytes[i] != std::byte{0})
      return ::testing::AssertionFailure() << "byte " << i << " is not 0";
  return ::testing::AssertionSuccess();
}

/** Byte @p at of the body, for a packet that is only needed once. */
std::byte body_of(const hdmi_packet &p, std::size_t at) { return p.body[at]; }

/** Whether header and body add up to 0. */
bool adds_up(const hdmi_packet &p) {
  unsigned sum = 0;
  for (const std::byte b : p.header)
    sum += std::to_integer<unsigned>(b);
  for (const std::byte b : p.body)
    sum += std::to_integer<unsigned>(b);
  return sum % 256 == 0;
}

video_timing vic(unsigned number) { return all_modes::cta(static_cast<std::uint8_t>(number)).value(); }

edid_info television() {
  edid_info out;
  out.hdmi.hdmi = true;
  return out;
}

TEST(InfoframeTest, TellsWhatThePixelsAre) {
  const hdmi_packet p = avi_infoframe(vic(16), best_format(vic(16), television()), television());
  EXPECT_TRUE(is(p.header.as_span(), {0x82, 2, 13}));
  EXPECT_TRUE(is(p.body.as_span(), {0x1D + 0x08, 0x12, 0x28, 0x00, 16})) << "RGB, 16:9";
  EXPECT_TRUE(adds_up(p));
}

TEST(InfoframeTest, TheRangeIsOnlyNamedIfTheMonitorListens) {
  edid_info tv = television();
  EXPECT_EQ(best_format(vic(16), tv).range, color_range::limited) << "what a television expects";
  EXPECT_EQ(best_format(vic(1), tv).range, color_range::full);
  EXPECT_EQ(best_format(*all_modes::dmt(0x44), tv).range, color_range::full);
  tv.rgb_range_selectable = true;
  const picture_format full = best_format(vic(16), tv);
  EXPECT_EQ(full.range, color_range::full);
  EXPECT_EQ(body_of(avi_infoframe(vic(16), full, tv), 3), std::byte{2U << 2U});
  edid_info dvi;
  EXPECT_EQ(best_format(vic(16), dvi).range, color_range::full);

  picture_format ycbcr;
  ycbcr.encoding = pixel_encoding::ycbcr444;
  ycbcr.range = color_range::full;
  EXPECT_EQ(body_of(avi_infoframe(vic(16), ycbcr, tv), 5), std::byte{0});
  tv.ycbcr_range_selectable = true;
  EXPECT_EQ(body_of(avi_infoframe(vic(16), ycbcr, tv), 5), std::byte{1U << 6U});
}

TEST(InfoframeTest, TheMatrixFollowsTheSize) {
  picture_format f;
  const auto matrix = [](const picture_format &of, const video_timing &t) {
    return std::to_integer<unsigned>(body_of(avi_infoframe(t, of, television()), 2)) >> 6U;
  };
  EXPECT_EQ(matrix(f, vic(16)), 0U) << "RGB has none";
  f.encoding = pixel_encoding::ycbcr422;
  EXPECT_EQ(matrix(f, vic(16)), 2U) << "BT.709";
  EXPECT_EQ(matrix(f, vic(3)), 1U) << "BT.601";
  f.space = color_space::bt709;
  EXPECT_EQ(matrix(f, vic(3)), 2U);
  f.space = color_space::bt2020;
  EXPECT_EQ(matrix(f, vic(16)), 3U);
  EXPECT_EQ(body_of(avi_infoframe(vic(16), f, television()), 3), std::byte{0x60});
  EXPECT_EQ(body_of(avi_infoframe(vic(16), f, television()), 1), std::byte{0x32});
  EXPECT_EQ(best_format(vic(97), television(), true).encoding, pixel_encoding::ycbcr420);
}

TEST(InfoframeTest, OldTelevisionsKnowUhdByAnotherNumber) {
  const edid_info old = television();
  const auto named = hdmi_vendor_infoframe(vic(95), old);
  ASSERT_TRUE(named);
  EXPECT_TRUE(is(named->header.as_span(), {0x81, 1, 5}));
  EXPECT_TRUE(is(named->body.as_span(), {0x49, 0x03, 0x0C, 0x00, 0x20, 1}));
  EXPECT_TRUE(adds_up(*named));
  EXPECT_EQ(body_of(avi_infoframe(vic(95), {}, old), 4), std::byte{0});
  EXPECT_FALSE(hdmi_vendor_infoframe(vic(16), old));
  EXPECT_FALSE(hdmi_vendor_infoframe(vic(97), old)) << "60 Hz is of HDMI 2.0";

  edid_info newer = old;
  newer.hdmi.scdc = true;
  EXPECT_FALSE(hdmi_vendor_infoframe(vic(95), newer));
  EXPECT_EQ(body_of(avi_infoframe(vic(95), {}, newer), 4), std::byte{95});
  video_timing from_list = vic(98); // as the EDID gives it
  from_list.vic = 0;
  from_list.hdmi_vic = 4;
  EXPECT_EQ(body_of(hdmi_vendor_infoframe(from_list, newer).value(), 5), std::byte{4});
}

TEST(InfoframeTest, NewNumbersNeedANewVersion) {
  edid_info tv = television();
  tv.hdmi.scdc = true;
  const hdmi_packet p = avi_infoframe(vic(219), {}, tv);
  EXPECT_EQ(p.header[1], std::byte{3});
  EXPECT_EQ(p.body[4], std::byte{219});
  EXPECT_TRUE(adds_up(p));
}

TEST(InfoframeTest, DoubledPixelsAreNamed) {
  EXPECT_EQ(body_of(avi_infoframe(vic(6), {}, television()), 5), std::byte{1});
  EXPECT_EQ(body_of(avi_infoframe(vic(5), {}, television()), 5), std::byte{0});
}

TEST(InfoframeTest, TellsWhoSends) {
  const hdmi_packet p = spd_infoframe("ACME", "A product with a long name", spd_source::pc);
  EXPECT_TRUE(is(p.header.as_span(), {0x83, 1, 25}));
  EXPECT_TRUE(adds_up(p));
  EXPECT_EQ(p.body[1], std::byte{'A'});
  EXPECT_EQ(p.body[5], std::byte{0});
  EXPECT_EQ(p.body[24], std::byte{'a'}) << "the 16th character is the last";
  EXPECT_EQ(p.body[25], std::byte{9});
  EXPECT_EQ(p.body[26], std::byte{0});
  EXPECT_TRUE(adds_up(spd_infoframe("", "", spd_source::unknown)));
}

TEST(InfoframeTest, TellsWhatTheSoundIs) {
  const hdmi_packet p = audio_infoframe(8, 0x13);
  EXPECT_TRUE(is(p.header.as_span(), {0x84, 1, 10}));
  EXPECT_TRUE(is(p.body.as_span(), {0x57, 7, 0, 0, 0x13}));
  const dp_packet d = audio_packet(8, 0x13);
  EXPECT_TRUE(is(d.header.as_span(), {0, 0x84, 0x1B, 0x48}));
  EXPECT_TRUE(is(d.data.as_span(), {7, 0, 0, 0x13}));
}

TEST(InfoframeTest, TurnsHdrOnAndOff) {
  hdr_metadata h;
  h.colors = {{13250, 34500, 7500, 3000, 34000, 16000, 15635, 16450}};
  h.max_nits = 1000;
  h.min_nits = 50;
  h.max_content = 800;
  h.max_average = 300;
  const dp_packet d = hdr_packet(h);
  EXPECT_TRUE(is(d.header.as_span(), {0, 0x87, 0x1D, 0x4C}));
  EXPECT_TRUE(
      is(d.data.as_span(), {1,    26,   2,    0,    0xC2, 0x33, 0xC4, 0x86, 0x4C, 0x1D, 0xB8, 0x0B, 0xD0, 0x84,
                            0x80, 0x3E, 0x13, 0x3D, 0x42, 0x40, 0xE8, 0x03, 0x32, 0x00, 0x20, 0x03, 0x2C, 0x01}));
  EXPECT_TRUE(adds_up(hdr_infoframe(h)));
  h.hlg = true;
  EXPECT_EQ(body_of(hdr_infoframe(h), 1), std::byte{3});
  EXPECT_TRUE(is(hdr_infoframe(reloco::nullopt).body.as_span(), {0x5E}));
}

TEST(InfoframeTest, AsksForALowDelay) {
  EXPECT_TRUE(is(low_latency_infoframe(true).body.as_span(), {0x7D, 0xD8, 0x5D, 0xC4, 1, 2}));
  EXPECT_TRUE(adds_up(low_latency_infoframe(false)));
}

TEST(InfoframeTest, DisplayPortHasAPacketForTheColours) {
  picture_format f;
  EXPECT_TRUE(is(vsc_packet(f).header.as_span(), {0, 7, 5, 0x13}));
  const auto two = [](const picture_format &of) {
    const dp_packet p = vsc_packet(of);
    return std::to_integer<unsigned>(p.data[16]) << 8U | std::to_integer<unsigned>(p.data[17]);
  };
  EXPECT_EQ(two(f), 0x0001U);
  f.space = color_space::bt2020;
  f.bits_per_color = 10;
  EXPECT_EQ(two(f), 0x0602U);
  f.encoding = pixel_encoding::ycbcr420;
  f.range = color_range::limited;
  EXPECT_EQ(two(f), 0x3782U);
  f.space = color_space::standard;
  f.bits_per_color = 12;
  EXPECT_EQ(two(f), 0x3183U);
  f.space = color_space::bt601;
  f.encoding = pixel_encoding::ycbcr444;
  f.bits_per_color = 6;
  EXPECT_EQ(two(f), 0x1080U);
}

} // namespace
