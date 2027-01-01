// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Video modes: the tables, the formulas and the choice (display/video_timing.hpp). The expected numbers are those of
// edid-decode, with which scripts/gen_video_modes.py makes the tables.

#include <structo/display/video_timing.hpp>

#include <reloco/array.hpp>

#include <gtest/gtest.h>

#include <cstdint>

namespace {

using namespace structo::display;

/** A mode from its numbers in the order of a modeline, but with lengths. */
video_timing mode(std::uint32_t khz, std::uint16_t w, std::uint16_t hf, std::uint16_t hs, std::uint16_t hb,
                  std::uint16_t h, std::uint16_t vf, std::uint16_t vs, std::uint16_t vb, bool hp, bool vp) {
  video_timing out;
  out.pixel_khz = khz;
  out.h_active = w;
  out.h_front = hf;
  out.h_sync = hs;
  out.h_back = hb;
  out.v_active = h;
  out.v_front = vf;
  out.v_sync = vs;
  out.v_back = vb;
  out.h_positive = hp;
  out.v_positive = vp;
  return out;
}

TEST(VideoTimingTest, KnowsTheModesOfTelevision) {
  const auto hd = all_modes::cta(16);
  ASSERT_TRUE(hd);
  EXPECT_TRUE(hd->same_signal(mode(148'500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true)));
  EXPECT_EQ(hd->refresh_mhz(), 60'000U);
  EXPECT_EQ(hd->line_hz(), 67'500U);
  EXPECT_EQ(hd->aspect, picture_aspect::r16_9);
  EXPECT_EQ(hd->vic, 16);
  const auto uhd = all_modes::cta(97);
  ASSERT_TRUE(uhd);
  EXPECT_TRUE(uhd->same_signal(mode(594'000, 3840, 176, 88, 296, 2160, 8, 10, 72, true, true)));
  ASSERT_TRUE(all_modes::cta(219)); // the last one, behind the gap in the numbers
  EXPECT_EQ(all_modes::cta(219)->h_active, 4096);
  EXPECT_EQ(all_modes::cta(219)->refresh_mhz(), 120'000U);
  ASSERT_TRUE(all_modes::cta(193));
  EXPECT_EQ(all_modes::cta(193)->h_active, 5120);
  EXPECT_TRUE(all_modes::cta(1)->same_signal(safe_mode()));
}

TEST(VideoTimingTest, CountsTheFieldsOfAnInterlacedMode) {
  const auto t = all_modes::cta(5); // 1080i60
  ASSERT_TRUE(t);
  EXPECT_TRUE(t->interlaced);
  EXPECT_EQ(t->v_active, 1080);
  EXPECT_EQ(t->v_total(), 1125U);
  EXPECT_EQ(t->refresh_mhz(), 60'000U);
}

TEST(VideoTimingTest, FindsTheNumberOfASignal) {
  for (unsigned vic = 1; vic < 256; ++vic) {
    const auto t = all_modes::cta(static_cast<std::uint8_t>(vic));
    if (!t)
      continue;
    const auto found = all_modes::cta_like(*t);
    ASSERT_TRUE(found) << vic;
    EXPECT_TRUE(found->same_signal(*t)) << vic;
    EXPECT_EQ(found->aspect, t->aspect) << vic;
    EXPECT_LE(found->vic, vic) << "some are there twice, such as 8 and 12";
  }
  video_timing t = *all_modes::cta(3);
  t.vic = 0;
  EXPECT_EQ(all_modes::cta_like(t)->vic, 3) << "16:9";
  t.aspect = picture_aspect::unknown;
  EXPECT_EQ(all_modes::cta_like(t)->vic, 2) << "4:3 comes first";
  t.pixel_khz += 1;
  EXPECT_FALSE(all_modes::cta_like(t));
  EXPECT_FALSE(no_modes::cta_like(*all_modes::cta(3)));
}

TEST(VideoTimingTest, HasNoModeForOtherNumbers) {
  for (const unsigned vic : {0U, 128U, 160U, 192U, 220U, 255U})
    EXPECT_FALSE(all_modes::cta(static_cast<std::uint8_t>(vic))) << vic;
  for (const unsigned id : {0U, 0x59U, 0xFFU})
    EXPECT_FALSE(all_modes::dmt(static_cast<std::uint8_t>(id))) << id;
  EXPECT_FALSE(no_modes::cta(16));
  EXPECT_FALSE(no_modes::dmt(4));
  EXPECT_FALSE(no_modes::dmt(1920, 1080, 60));
}

TEST(VideoTimingTest, AllModesOfTheTablesAreSound) {
  unsigned count = 0;
  auto look = [&count](const reloco::optional<video_timing> &t, unsigned number) {
    if (!t)
      return;
    ++count;
    EXPECT_GE(t->h_active, 640) << number;
    EXPECT_GE(t->v_active, 240) << number;
    EXPECT_GT(t->h_sync, 0) << number;
    EXPECT_GT(t->v_sync, 0) << number;
    EXPECT_GE(t->refresh_mhz(), 23'900U) << number;
    EXPECT_LE(t->refresh_mhz(), 240'000U) << number;
  };
  for (unsigned i = 0; i < 256; ++i) {
    look(all_modes::cta(static_cast<std::uint8_t>(i)), i);
    look(all_modes::dmt(static_cast<std::uint8_t>(i)), i);
  }
  EXPECT_EQ(count, 154U + 88U);
}

TEST(VideoTimingTest, KnowsTheModesOfComputers) {
  ASSERT_TRUE(all_modes::dmt(0x10));
  EXPECT_TRUE(all_modes::dmt(0x10)->same_signal(mode(65'000, 1024, 24, 136, 160, 768, 3, 6, 29, false, false)));
  ASSERT_TRUE(all_modes::dmt(4));
  EXPECT_TRUE(all_modes::dmt(4)->same_signal(safe_mode())) << "its border counts as a pause";
  ASSERT_TRUE(all_modes::dmt(5));
  EXPECT_EQ(all_modes::dmt(5)->refresh_mhz(), 72'809U);
  ASSERT_TRUE(all_modes::dmt(0x44)); // is calculated
  EXPECT_TRUE(all_modes::dmt(0x44)->same_signal(mode(154'000, 1920, 48, 32, 80, 1200, 3, 6, 26, true, false)));
  EXPECT_TRUE(all_modes::dmt(0x44)->reduced);

  const auto by_size = all_modes::dmt(1920, 1200, 60); // the one with long pauses
  ASSERT_TRUE(by_size);
  EXPECT_EQ(by_size->pixel_khz, 193'250U);
  ASSERT_TRUE(all_modes::dmt(1280, 1024, 75));
  EXPECT_EQ(all_modes::dmt(1280, 1024, 75)->pixel_khz, 135'000U);
  EXPECT_FALSE(all_modes::dmt(1280, 1024, 76));
  EXPECT_FALSE(all_modes::dmt(1024, 768, 87)) << "interlaced";
}

TEST(VideoTimingTest, CalculatesModes) {
  struct example {
    timing_formula how;
    std::uint32_t rate;
    video_timing result;
  };
  const reloco::array<example, 6> examples{{
      {timing_formula::cvt, 60'000, mode(173'000, 1920, 128, 200, 328, 1080, 3, 5, 32, false, true)},
      {timing_formula::gtf, 60'000, mode(172'798, 1920, 120, 208, 328, 1080, 1, 3, 34, false, true)},
      {timing_formula::cvt_reduced, 60'000, mode(138'500, 1920, 48, 32, 80, 1080, 3, 5, 23, true, false)},
      {timing_formula::cvt_reduced_2, 60'000, mode(133'320, 1920, 8, 32, 40, 1080, 17, 8, 6, true, false)},
      {timing_formula::cvt_reduced, 240'000, mode(1'398'750, 3440, 48, 32, 80, 1440, 3, 10, 166, true, false)},
      {timing_formula::cvt_reduced_2_video, 60'000, mode(556'188, 4096, 8, 32, 40, 2160, 48, 8, 6, true, false)},
  }};
  for (const example &e : examples) {
    const auto got = calculate_timing(e.how, e.result.h_active, e.result.v_active, e.rate);
    ASSERT_TRUE(got);
    EXPECT_TRUE(got->same_signal(e.result)) << got->pixel_khz << " " << got->h_front << " " << got->v_back;
    EXPECT_NEAR(got->refresh_mhz(), e.rate, 200);
  }
}

TEST(VideoTimingTest, AFormulaRefusesWhatMakesNoSense) {
  EXPECT_FALSE(calculate_timing(timing_formula::cvt_reduced, 8, 1, 1000)) << "less than one step of the clock";
  const reloco::array<timing_formula, 5> all{{timing_formula::gtf, timing_formula::cvt, timing_formula::cvt_reduced,
                                              timing_formula::cvt_reduced_2, timing_formula::cvt_reduced_2_video}};
  for (const timing_formula how : all) {
    EXPECT_FALSE(calculate_timing(how, 0, 480, 60'000));
    EXPECT_FALSE(calculate_timing(how, 640, 0, 60'000));
    EXPECT_FALSE(calculate_timing(how, 640, 480, 0));
    EXPECT_FALSE(calculate_timing(how, 640, 480, UINT32_MAX));
    EXPECT_FALSE(calculate_timing(how, 65'535, 65'535, 60'000));
    EXPECT_TRUE(calculate_timing(how, 16'384, 16'384, 500'000));
    for (std::uint32_t rate = 1000; rate <= 500'000; rate += 4990) // nothing between may fail an assertion
      for (const unsigned size : {8U, 9U, 320U, 1366U, 16'384U}) {
        const auto t = calculate_timing(how, static_cast<std::uint16_t>(size), static_cast<std::uint16_t>(size), rate);
        EXPECT_TRUE(!t || (t->h_sync != 0 && t->h_total() > t->h_active));
      }
  }
}

TEST(VideoTimingTest, DividesWithoutADivision) {
  EXPECT_EQ(detail::divide(0, 1), 0U);
  EXPECT_EQ(detail::divide(UINT64_MAX, 1), UINT64_MAX);
  EXPECT_EQ(detail::divide(UINT64_MAX, (std::uint64_t{1} << 63U) - 1U), UINT64_MAX / ((std::uint64_t{1} << 63U) - 1U));
  std::uint64_t a = 0x9E3779B97F4A7C15;
  for (unsigned i = 0; i < 20'000; ++i) {
    a = a * 6364136223846793005U + 1442695040888963407U;
    const std::uint64_t n = a >> (i % 60U);
    const std::uint64_t d = ((a * 31U) >> (1U + i % 62U)) | 1U;
    ASSERT_EQ(detail::divide(n, d), n / d) << n << " / " << d;
  }
}

TEST(VideoTimingTest, LimitsSayWhatTheHardwareCanDo) {
  const video_timing hd = *all_modes::cta(16);
  EXPECT_TRUE(output_limits{}.allow(hd));
  EXPECT_FALSE(output_limits{}.allow(*all_modes::cta(5))) << "interlaced";
  EXPECT_FALSE(output_limits{}.allow(video_timing{}));
  const auto with = [](auto change) {
    output_limits out;
    change(out);
    return out;
  };
  EXPECT_FALSE(with([](output_limits &l) { l.max_pixel_khz = 148'499; }).allow(hd));
  EXPECT_TRUE(with([](output_limits &l) { l.max_pixel_khz = 148'500; }).allow(hd));
  EXPECT_FALSE(with([](output_limits &l) { l.min_pixel_khz = 148'501; }).allow(hd));
  EXPECT_FALSE(with([](output_limits &l) { l.max_h_active = 1919; }).allow(hd));
  EXPECT_FALSE(with([](output_limits &l) { l.max_v_active = 1079; }).allow(hd));
  EXPECT_FALSE(with([](output_limits &l) { l.max_field = 1900; }).allow(hd));
  EXPECT_TRUE(with([](output_limits &l) { l.h_step = 4; }).allow(hd));
  EXPECT_FALSE(with([](output_limits &l) { l.h_step = 8; }).allow(hd)) << "44 pixels of sync";
  EXPECT_FALSE(with([](output_limits &l) { l.min_h_blank = 281; }).allow(hd));
  EXPECT_FALSE(with([](output_limits &l) { l.min_v_blank = 46; }).allow(hd));
  EXPECT_TRUE(with([](output_limits &l) { l.interlaced = true; }).allow(*all_modes::cta(5)));
}

/** Notes with one thing set. */
mode_notes preferred() {
  mode_notes out;
  out.preferred = true;
  return out;
}

TEST(VideoTimingTest, PicksWhatTheMonitorPrefers) {
  mode_picker picker;
  EXPECT_FALSE(picker.best());
  picker.offer(*all_modes::cta(97), {});
  picker.offer(*all_modes::cta(16), preferred());
  picker.offer(*all_modes::cta(95), {});
  ASSERT_TRUE(picker.best());
  EXPECT_EQ(picker.best()->vic, 16);
  EXPECT_TRUE(picker.notes().preferred);
}

TEST(VideoTimingTest, PicksTheLargestAndFastestThatFits) {
  output_limits limits;
  limits.max_pixel_khz = 300'000;
  mode_picker picker(limits);
  picker.offer(*all_modes::cta(97), preferred()); // needs 594 MHz
  for (const unsigned vic : {4U, 34U, 16U, 95U, 93U, 31U})
    picker.offer(*all_modes::cta(static_cast<std::uint8_t>(vic)), {});
  ASSERT_TRUE(picker.best());
  EXPECT_EQ(picker.best()->vic, 95) << "3840x2160 at 30 Hz";
}

TEST(VideoTimingTest, PicksWhatTheUserWants) {
  mode_wish wish;
  wish.width = 1920;
  wish.height = 1080;
  wish.refresh_mhz = 50'000;
  const auto pick = [](const mode_wish &w) {
    mode_picker picker(output_limits{}, w);
    picker.offer(*all_modes::cta(97), preferred());
    for (const unsigned vic : {16U, 31U, 34U, 4U})
      picker.offer(*all_modes::cta(static_cast<std::uint8_t>(vic)), {});
    return picker.best()->vic;
  };
  EXPECT_EQ(pick(wish), 31);
  wish.refresh_mhz = 29'970;
  EXPECT_EQ(pick(wish), 34);
  wish.refresh_mhz = 0;
  EXPECT_EQ(pick(wish), 16) << "the fastest";
  wish.width = 1600;
  EXPECT_EQ(pick(wish), 97) << "the monitor has no such size";
}

TEST(VideoTimingTest, AModeThatNeeds420IsOnlyForThoseWhoCan) {
  mode_notes notes;
  notes.only_420 = true;
  mode_picker cannot;
  cannot.offer(*all_modes::cta(97), notes);
  EXPECT_FALSE(cannot.best());
  mode_picker can(output_limits{}, {}, true);
  can.offer(*all_modes::cta(97), notes);
  ASSERT_TRUE(can.best());
  EXPECT_TRUE(can.notes().only_420);
}

} // namespace
