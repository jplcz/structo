// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// EDIDs: those that edid_writer.hpp makes are read by edid.hpp, and so are broken ones.

#include <structo/display/edid.hpp>
#include <structo/display/edid_writer.hpp>

#include <gtest/gtest.h>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace {

using namespace structo::display;
using block = reloco::array<std::byte, edid_block_size>;

/** A mode that was found. */
struct found_mode {
  video_timing timing{};
  mode_notes notes{};
};

/** Reads blocks and keeps the modes. */
template <typename Modes = all_modes> struct RELOCO_OWNER reading {
  edid_reader<Modes> reader{};
  std::vector<found_mode> modes{};

  reloco::result<void> add(const block &b) {
    auto keep = [this](const video_timing &t, const mode_notes &n) { modes.push_back({t, n}); };
    return reader.add(b.as_span(), keep);
  }
  /** The mode with this number in CTA-861. */
  reloco::optional<found_mode> vic(unsigned number) const {
    for (const found_mode &m : modes)
      if (m.timing.vic == number)
        return m;
    return reloco::nullopt;
  }
};

/** Makes the sum right again after a change. */
void mend(block &b) { structo::display::detail::write_checksum(b.as_span()); }

void set(block &b, std::size_t at, std::initializer_list<unsigned> bytes) {
  for (const unsigned v : bytes)
    b[at++] = static_cast<std::byte>(v);
}

edid_info monitor() {
  edid_info out;
  out.manufacturer = edid_text("TST");
  out.product = 0x1234;
  out.serial = 0xA1B2C3D4;
  out.name = edid_text("TEST PANEL");
  out.week = 7;
  out.year = 2026;
  out.bits_per_color = 10;
  out.interface = edid_interface::display_port;
  out.width_cm = 60;
  out.height_cm = 34;
  out.gamma_percent = 220;
  for (std::size_t i = 0; i < 8; ++i)
    out.chromaticity[i] = static_cast<std::uint16_t>(100U * i + 101U);
  out.min_v_hz = 48;
  out.max_v_hz = 300;
  out.min_h_khz = 30;
  out.max_h_khz = 400;
  out.max_pixel_khz = 1'400'000;
  out.continuous = true;
  out.ycbcr444 = true;
  out.ycbcr422 = true;
  out.basic_audio = true;
  return out;
}

/** A base block with the given extensions. */
block base(const edid_info &about, std::uint8_t extensions = 0, unsigned vic = 16) {
  block out{};
  const reloco::array<video_timing, 1> modes{{*all_modes::cta(static_cast<std::uint8_t>(vic))}};
  const auto written = write_edid_base(out.as_span(), about, modes.as_span(), extensions);
  EXPECT_TRUE(written);
  return out;
}
block base(std::uint8_t extensions = 0) { return base(monitor(), extensions); }

TEST(EdidTest, ReadsWhatTheMonitorIs) {
  reading<> r;
  EXPECT_EQ(r.reader.blocks(), 1U);
  ASSERT_TRUE(r.add(base(3)));
  EXPECT_EQ(r.reader.blocks(), 4U);
  const edid_info &i = r.reader.info();
  const edid_info want = monitor();
  EXPECT_EQ(i.version, 1);
  EXPECT_EQ(i.revision, 4);
  EXPECT_TRUE(i.manufacturer.view() == "TST");
  EXPECT_TRUE(i.name.view() == "TEST PANEL");
  EXPECT_EQ(i.product, want.product);
  EXPECT_EQ(i.serial, want.serial);
  EXPECT_EQ(i.week, 7);
  EXPECT_EQ(i.year, 2026);
  EXPECT_TRUE(i.digital);
  EXPECT_EQ(i.interface, edid_interface::display_port);
  EXPECT_EQ(i.bits_per_color, 10);
  EXPECT_EQ(i.width_cm, 60);
  EXPECT_EQ(i.height_cm, 34);
  EXPECT_EQ(i.gamma_percent, 220);
  for (std::size_t k = 0; k < 8; ++k)
    EXPECT_EQ(i.chromaticity[k], want.chromaticity[k]) << k;
  EXPECT_EQ(i.min_v_hz, 48);
  EXPECT_EQ(i.max_v_hz, 300);
  EXPECT_EQ(i.min_h_khz, 30);
  EXPECT_EQ(i.max_h_khz, 400);
  EXPECT_EQ(i.max_pixel_khz, 1'400'000U);
  EXPECT_TRUE(i.continuous && i.ycbcr444 && i.ycbcr422);
  EXPECT_FALSE(i.hdmi.hdmi);
}

TEST(EdidTest, FindsThePreferredMode) {
  reading<> r;
  ASSERT_TRUE(r.add(base()));
  ASSERT_EQ(r.modes.size(), 2U);
  EXPECT_TRUE(r.modes.at(0).timing.same_signal(safe_mode())); // an established one
  EXPECT_FALSE(r.modes.at(0).notes.preferred);
  EXPECT_TRUE(r.modes.at(1).timing.same_signal(*all_modes::cta(16)));
  EXPECT_EQ(r.modes.at(1).timing.vic, 16) << "its number is found";
  EXPECT_TRUE(r.modes.at(1).notes.preferred);
  EXPECT_TRUE(r.modes.at(1).notes.native);
}

TEST(EdidTest, NeedsNoTables) {
  reading<no_modes> none;
  ASSERT_TRUE(none.add(base()));
  ASSERT_EQ(none.modes.size(), 1U) << "only what is described in full";
  EXPECT_TRUE(none.modes.at(0).timing.same_signal(*all_modes::cta(16)));
  EXPECT_EQ(none.modes.at(0).timing.vic, 0);
  reading<tv_modes> tv;
  ASSERT_TRUE(tv.add(base()));
  ASSERT_EQ(tv.modes.size(), 1U);
  EXPECT_EQ(tv.modes.at(0).timing.vic, 16);
}

TEST(EdidTest, ReadsStandardTimingsAndCvtCodes) {
  block b = base();
  set(b, 38, {0xD1, 0xC0, 0x8B, 0xC0, 0x31, 0x40, 0x00, 0x00}); // 1080p, 1360x765 (in no table), 640x480, nothing
  set(b, 90, {0, 0, 0, 0xF8, 0, 1, 0x37, 0x44, 0x31, 0, 0, 0, 0, 0, 0, 0, 0, 0}); // 2000x1125 or so
  mend(b);
  reading<> r;
  ASSERT_TRUE(r.add(b));
  ASSERT_EQ(r.modes.size(), 1U + 3U + 1U + 2U);
  EXPECT_EQ(r.modes.at(1).timing.pixel_khz, 148'500U);
  EXPECT_EQ(r.modes.at(2).timing.h_active, 1360);
  EXPECT_EQ(r.modes.at(2).timing.v_active, 765);
  EXPECT_EQ(r.modes.at(2).timing.pixel_khz, 84'396U) << "by GTF";
  EXPECT_TRUE(r.modes.at(3).timing.same_signal(safe_mode()));
  const video_timing &reduced = r.modes.at(5).timing;
  EXPECT_EQ(reduced.v_active, (0x437 + 1) * 2);
  EXPECT_TRUE(reduced.reduced);
  EXPECT_FALSE(r.modes.at(6).timing.reduced);
  EXPECT_TRUE(r.modes.at(6).notes.preferred == false && r.modes.at(6).timing.refresh_mhz() < 51'000U);
}

TEST(EdidTest, ReadsTheThirdListOfEstablishedTimings) {
  block b = base();
  set(b, 90, {0, 0, 0, 0xF7, 0, 10, 0x80, 0, 0, 0, 0, 0x10, 0, 0, 0, 0, 0, 0});
  mend(b);
  reading<> r;
  ASSERT_TRUE(r.add(b));
  ASSERT_EQ(r.modes.size(), 4U);
  EXPECT_TRUE(r.modes.at(2).timing.same_signal(*all_modes::dmt(0x01)));
  EXPECT_TRUE(r.modes.at(3).timing.same_signal(*all_modes::dmt(0x4a))) << "the last one";
}

TEST(EdidTest, ADetailedTimingWithATooShortPauseIsMended) {
  block b = base();
  b[57] = std::byte{0x40}; // 64 pixels of pause for 88 + 44
  b[58] = static_cast<std::byte>(std::to_integer<unsigned>(b[58]) & 0xF0U);
  mend(b);
  reading<> r;
  ASSERT_TRUE(r.add(b));
  EXPECT_EQ(r.modes.at(1).timing.h_total(), 1920U + 88U + 44U + 1U);
}

TEST(EdidTest, RefusesABadBaseBlock) {
  const block good = base();
  reading<> r;
  auto none = [](const video_timing & /*t*/, const mode_notes & /*n*/) { ADD_FAILURE(); };
  EXPECT_EQ(r.reader.add(good.as_span().first(127), none).error(), reloco::error::invalid_argument);
  for (std::size_t i = 0; i < good.size(); ++i) {
    block bad = good;
    bad[i] ^= std::byte{0x10};
    EXPECT_EQ(r.reader.add(bad.as_span(), none).error(), reloco::error::protocol_error) << i;
  }
  block bad = good;
  bad[3] = std::byte{0xFE};
  mend(bad);
  EXPECT_EQ(r.add(bad).error(), reloco::error::protocol_error);
  bad = good;
  bad[18] = std::byte{2};
  mend(bad);
  EXPECT_EQ(r.add(bad).error(), reloco::error::unsupported_operation);
  EXPECT_TRUE(r.add(block{}).error() == reloco::error::protocol_error) << "a monitor without an EDID";
  EXPECT_TRUE(r.add(good)) << "and it can be tried again";
}

/** An extension of CTA-861 with everything. */
block extension(const edid_info &about) {
  block out{};
  edid_cta_writer w(out.as_span());
  const reloco::array<std::uint8_t, 4> codes{{128 + 16, 4, 97, 193}};
  const reloco::array<std::uint8_t, 1> only{{102}};
  const reloco::array<edid_audio, 2> sound{{{1, 8, 0x7F, 7}, {10, 6, 7, 1}}};
  EXPECT_TRUE(w.modes(codes.as_span()));
  EXPECT_TRUE(w.audio(sound.as_span(), 0x00010F));
  EXPECT_TRUE(w.hdmi(about.hdmi));
  EXPECT_TRUE(w.also_420(4)); // the third mode
  EXPECT_TRUE(w.modes(only.as_span(), true));
  EXPECT_TRUE(w.hdr(about.hdr));
  EXPECT_TRUE(w.colors(about.colorimetry, true, false));
  EXPECT_TRUE(w.timing(*calculate_timing(timing_formula::cvt_reduced, 2560, 1440, 60'000), 600, 340));
  EXPECT_EQ(w.hdr({}).error(), reloco::error::invalid_state) << "after the detailed ones";
  w.finish(about);
  return out;
}

edid_info television() {
  edid_info out = monitor();
  out.hdmi.hdmi = true;
  out.hdmi.physical_address = 0x1200;
  out.hdmi.max_tmds_khz = 600'000;
  out.hdmi.rgb_30 = out.hdmi.rgb_36 = out.hdmi.deep_ycbcr444 = true;
  out.hdmi.ycbcr420_30 = true;
  out.hdmi.scdc = out.hdmi.scrambles_below_340 = out.hdmi.auto_low_latency = true;
  out.hdmi.max_frl = 6;
  out.hdmi.vrr_min_hz = 48;
  out.hdmi.vrr_max_hz = 600;
  out.hdr.sdr = out.hdr.pq = out.hdr.static_type1 = true;
  out.hdr.max_code = 115;
  out.hdr.average_code = 51;
  out.hdr.min_code = 10;
  out.colorimetry = edid_colorimetry::bt2020_rgb | edid_colorimetry::dci_p3;
  return out;
}

TEST(EdidTest, ReadsWhatHdmiAdds) {
  const edid_info want = television();
  reading<> r;
  ASSERT_TRUE(r.add(base(want, 1)));
  r.modes.clear();
  ASSERT_TRUE(r.add(extension(want)));
  const edid_info &i = r.reader.info();
  EXPECT_TRUE(i.hdmi.hdmi);
  EXPECT_EQ(i.hdmi.physical_address, 0x1200);
  EXPECT_EQ(i.hdmi.max_tmds_khz, 600'000U);
  EXPECT_TRUE(i.hdmi.rgb_30 && i.hdmi.rgb_36 && !i.hdmi.rgb_48 && i.hdmi.deep_ycbcr444);
  EXPECT_TRUE(i.hdmi.ycbcr420_30 && !i.hdmi.ycbcr420_36 && !i.hdmi.ycbcr420_48);
  EXPECT_TRUE(i.hdmi.scdc && i.hdmi.scrambles_below_340 && i.hdmi.auto_low_latency);
  EXPECT_EQ(i.hdmi.max_frl, 6);
  EXPECT_EQ(i.hdmi.vrr_min_hz, 48);
  EXPECT_EQ(i.hdmi.vrr_max_hz, 600);
  EXPECT_TRUE(i.hdr.sdr && !i.hdr.hdr_gamma && i.hdr.pq && !i.hdr.hlg && i.hdr.static_type1);
  EXPECT_EQ(i.hdr.max_code, 115);
  EXPECT_EQ(i.hdr.average_code, 51);
  EXPECT_EQ(i.hdr.min_code, 10);
  EXPECT_EQ(i.colorimetry, want.colorimetry);
  EXPECT_TRUE(i.rgb_range_selectable && !i.ycbcr_range_selectable);
  EXPECT_TRUE(i.basic_audio && i.ycbcr444 && i.ycbcr422);
  EXPECT_EQ(i.speakers, 0x10FU);
  ASSERT_EQ(i.audio_formats, 2);
  EXPECT_EQ(i.audio[0].format, 1);
  EXPECT_EQ(i.audio[0].channels, 8);
  EXPECT_EQ(i.audio[0].rates, 0x7F);
  EXPECT_EQ(i.audio[1].format, 10);
  EXPECT_EQ(i.audio[1].channels, 6);

  ASSERT_EQ(r.modes.size(), 6U);
  ASSERT_TRUE(r.vic(16) && r.vic(97) && r.vic(193) && r.vic(102));
  EXPECT_TRUE(r.vic(16)->notes.native);
  EXPECT_FALSE(r.vic(4)->notes.native || r.vic(4)->notes.ycbcr420);
  EXPECT_TRUE(r.vic(97)->notes.ycbcr420 && !r.vic(97)->notes.only_420) << "the map stands behind the modes";
  EXPECT_FALSE(r.vic(193)->notes.native) << "no bit, but a part of the number";
  EXPECT_TRUE(r.vic(102)->notes.only_420);
  EXPECT_EQ(r.modes.at(5).timing.h_active, 2560);
}

TEST(EdidTest, AnEmptyMapMeansAllModes) {
  block b{};
  edid_cta_writer w(b.as_span());
  const reloco::array<std::uint8_t, 2> codes{{96, 97}};
  ASSERT_TRUE(w.modes(codes.as_span()));
  ASSERT_TRUE(w.also_420(0));
  w.finish({});
  b[7] = std::byte{0xE1}; // the part has only its name now; the 4 bytes behind it are empty parts
  mend(b);
  reading<> r;
  ASSERT_TRUE(r.add(base(1)));
  ASSERT_TRUE(r.add(b));
  EXPECT_TRUE(r.vic(96)->notes.ycbcr420 && r.vic(97)->notes.ycbcr420);
}

TEST(EdidTest, ReadsTheOldNumbersOfHdmi) {
  block b{};
  set(b, 0, {2, 3, 4 + 12, 0, 0x6B, 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 0x3C, 0x20, 0x00, 0x60, 1, 4});
  mend(b);
  b[2] = std::byte{4 + 13};
  set(b, 4, {0x6C});
  set(b, 15, {1, 4, 9});
  b[14] = std::byte{0x60};
  b[2] = std::byte{4 + 13};
  mend(b);
  reading<> r;
  ASSERT_TRUE(r.add(base(1)));
  r.modes.clear();
  ASSERT_TRUE(r.add(b));
  ASSERT_EQ(r.modes.size(), 2U) << "9 is none";
  EXPECT_EQ(r.modes.at(0).timing.hdmi_vic, 1);
  EXPECT_EQ(r.modes.at(0).timing.vic, 0);
  EXPECT_TRUE(r.modes.at(0).timing.same_signal(*all_modes::cta(95)));
  EXPECT_EQ(r.modes.at(1).timing.h_active, 4096);
  EXPECT_EQ(r.reader.info().hdmi.max_tmds_khz, 300'000U);
}

TEST(EdidTest, ReadsDisplayId) {
  block b{};
  // Version 1.2, with a mode of type 1 that prefers 3440x1440 at 240 Hz, and a map with two modes of DMT.
  set(b, 0, {0x70, 0x12, 23 + 13, 0, 0, 0x03, 0, 20});
  set(b, 8, {0x62, 0x22, 0x02, 0x88, 0x6F, 0x0D, 0x9F, 0, 0x2F, 0x80, 0x1F, 0, 0x9F, 0x05, 0xB2, 0, 0x02, 0, 0x09, 0});
  set(b, 28, {0x07, 0, 10, 0x08, 0, 0, 0, 0, 0, 0, 0, 0, 0x80});
  mend(b);
  reading<> r;
  ASSERT_TRUE(r.add(base(1)));
  r.modes.clear();
  ASSERT_TRUE(r.add(b));
  ASSERT_EQ(r.modes.size(), 3U);
  const video_timing &t = r.modes.at(0).timing;
  EXPECT_TRUE(r.modes.at(0).notes.preferred);
  EXPECT_TRUE(t.same_signal(*calculate_timing(timing_formula::cvt_reduced, 3440, 1440, 240'000)))
      << t.pixel_khz << " " << t.h_back << " " << t.v_back;
  EXPECT_TRUE(r.modes.at(1).timing.same_signal(safe_mode()));
  EXPECT_TRUE(r.modes.at(2).timing.same_signal(*all_modes::dmt(0x50)));
}

TEST(EdidTest, ABadExtensionIsLeftOut) {
  const edid_info want = television();
  reading<> r;
  ASSERT_TRUE(r.add(base(want, 3)));
  block bad = extension(want);
  bad[40] ^= std::byte{1};
  EXPECT_EQ(r.add(bad).error(), reloco::error::protocol_error);
  EXPECT_FALSE(r.reader.info().hdmi.hdmi);
  block other{};
  set(other, 0, {0x10});
  mend(other);
  EXPECT_EQ(r.add(other).error(), reloco::error::unsupported_operation);
  ASSERT_TRUE(r.add(extension(want)));
  EXPECT_TRUE(r.reader.info().hdmi.hdmi);
}

TEST(EdidTest, Hdmi21CanSayThatThereAreMoreBlocks) {
  block b{};
  set(b, 0, {2, 3, 7, 0, 0xE2, 0x78, 5});
  mend(b);
  reading<> r;
  ASSERT_TRUE(r.add(base(1)));
  ASSERT_TRUE(r.add(b));
  EXPECT_EQ(r.reader.blocks(), 6U);
}

TEST(EdidTest, TextsAreHarmless) {
  edid_text t("a\x1b[31m\x80 and more than 13");
  EXPECT_TRUE(t.view() == "a?[31m? and m");
  EXPECT_TRUE(edid_text().view().empty());
}

TEST(EdidTest, WhatDoesNotFitIsNotWritten) {
  block b{};
  const video_timing hd = *all_modes::cta(16);
  const reloco::array<video_timing, 3> three{{hd, hd, hd}};
  EXPECT_EQ(write_edid_base(b.as_span(), monitor(), three.as_span(), 0).error(), reloco::error::capacity_exceeded);
  EXPECT_EQ(write_edid_base(b.as_span(), monitor(), {}, 0).error(), reloco::error::invalid_argument);
  EXPECT_EQ(write_edid_base(b.as_span().first(5), monitor(), three.as_span(), 0).error(),
            reloco::error::invalid_argument);
  edid_info about = monitor();
  about.manufacturer = edid_text("abc");
  EXPECT_EQ(write_edid_base(b.as_span(), about, three.as_span().first(1), 0).error(), reloco::error::invalid_argument);
  const reloco::array<video_timing, 1> fast{{*all_modes::cta(118)}}; // 3840x2160 at 120 Hz: 1188 MHz
  EXPECT_EQ(write_edid_base(b.as_span(), monitor(), fast.as_span(), 0).error(), reloco::error::out_of_range);

  edid_cta_writer w(b.as_span());
  const reloco::array<std::uint8_t, 31> many{};
  ASSERT_TRUE(w.modes(many.as_span()));
  ASSERT_TRUE(w.modes(many.as_span()));
  ASSERT_TRUE(w.modes(many.as_span()));
  EXPECT_EQ(w.modes(many.as_span()).error(), reloco::error::capacity_exceeded);
  ASSERT_TRUE(w.hdr({}));
  ASSERT_TRUE(w.hdr({}));
  EXPECT_EQ(w.hdmi(television().hdmi).error(), reloco::error::capacity_exceeded) << "the second part does not fit";
  EXPECT_EQ(w.timing(hd, 0, 0).error(), reloco::error::capacity_exceeded);
  ASSERT_TRUE(w.hdr(television().hdr)) << "and there is space again";
  w.finish({});
  EXPECT_TRUE(edid_checksum_ok(b.as_span()));
  edid_cta_writer nothing(b.as_span().first(3));
  EXPECT_EQ(nothing.hdr({}).error(), reloco::error::capacity_exceeded);
  nothing.finish({});
}

} // namespace
