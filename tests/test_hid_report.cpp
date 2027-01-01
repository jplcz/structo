// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include <reloco/array.hpp>
#include <reloco/inline_vector.hpp>
#include <reloco/span.hpp>

#include <structo/hw/hid_report.hpp>

#include <cstdint>

namespace {

using namespace structo::hw;
using bytes = reloco::span<const std::uint8_t>;
using events = reloco::inline_vector<input_event, 80>;

template <std::size_t N> events feed(hid_decoder<> &d, const reloco::array<std::uint8_t, N> &report) {
  events out;
  d.decode(report.as_span(), [&out](const input_event &e) noexcept { (void)out.try_push_back(e); });
  return out;
}

input_event key(std::uint16_t usage, bool down) {
  return make_key_event(usage, down ? input_key_state::pressed : input_key_state::released);
}

using report8 = reloco::array<std::uint8_t, 8>;

TEST(HidReport, BootKeyboardReportsChanges) {
  hid_decoder<> d;
  ASSERT_TRUE(d.parse(hid::boot_keyboard_descriptor.as_span()));
  EXPECT_FALSE(d.numbered());
  EXPECT_EQ(d.max_input_size(), 8u);
  EXPECT_TRUE(d.capabilities().has(input_class::keyboard));
  EXPECT_FALSE(d.capabilities().has(input_class::mouse));

  events e = feed(d, report8{0x02, 0, 0x04, 0, 0, 0, 0, 0}); // left shift + a
  ASSERT_EQ(e.size(), 3u);
  EXPECT_EQ(e[0], key(0xE1, true));
  EXPECT_EQ(e[1], key(0x04, true));
  EXPECT_EQ(e[2], make_sync_event());
  EXPECT_TRUE(feed(d, report8{0x02, 0, 0x04, 0, 0, 0, 0, 0}).empty());

  e = feed(d, report8{0x00, 0, 0x05, 0x04, 0, 0, 0, 0}); // a moves in the list, b joins, shift goes
  ASSERT_EQ(e.size(), 3u);
  EXPECT_EQ(e[0], key(0xE1, false));
  EXPECT_EQ(e[1], key(0x05, true));

  // Too many keys at once: nothing is known, so nothing changes.
  EXPECT_TRUE(feed(d, report8{0x00, 0, 1, 1, 1, 1, 1, 1}).empty());

  e = feed(d, report8{});
  EXPECT_EQ(e.size(), 3u);
  EXPECT_TRUE(feed(d, report8{}).empty());
}

TEST(HidReport, ReleaseAll) {
  hid_decoder<> d;
  ASSERT_TRUE(d.parse(hid::boot_keyboard_descriptor.as_span()));
  (void)feed(d, report8{0x01, 0, 0x28, 0, 0, 0, 0, 0});
  events e;
  d.release_all([&e](const input_event &x) noexcept { (void)e.try_push_back(x); });
  ASSERT_EQ(e.size(), 3u);
  EXPECT_EQ(e[0].value, 0);
  EXPECT_EQ(e[1].value, 0);
  e.clear();
  d.release_all([&e](const input_event &x) noexcept { (void)e.try_push_back(x); });
  EXPECT_TRUE(e.empty());
}

TEST(HidReport, Leds) {
  hid_decoder<> d;
  ASSERT_TRUE(d.parse(hid::boot_keyboard_descriptor.as_span()));
  reloco::array<std::uint8_t, 4> out{0xFF, 0xFF, 0xFF, 0xFF};
  const auto n = d.led_report(static_cast<std::uint8_t>(input_led::caps_lock), out.as_span());
  ASSERT_TRUE(n);
  EXPECT_EQ(*n, 1u);
  EXPECT_EQ(out[0], 0x02);
  EXPECT_EQ(d.led_report_id(), 0);
  EXPECT_EQ(d.led_report(0, out.as_span().first(0)).error(), reloco::error::capacity_exceeded);
  ASSERT_TRUE(d.parse(hid::boot_mouse_descriptor.as_span()));
  EXPECT_EQ(d.led_report(0, out.as_span()).error(), reloco::error::unsupported_operation);
}

TEST(HidReport, BootMouse) {
  hid_decoder<> d;
  ASSERT_TRUE(d.parse(hid::boot_mouse_descriptor.as_span()));
  EXPECT_EQ(d.max_input_size(), 3u);
  EXPECT_TRUE(d.capabilities().has(input_class::mouse));
  events e = feed(d, reloco::array<std::uint8_t, 3>{0x05, 0xFE, 3});
  ASSERT_EQ(e.size(), 5u);
  EXPECT_EQ(e[0], make_button_event(input_button::left, true));
  EXPECT_EQ(e[1], make_button_event(input_button::middle, true));
  EXPECT_EQ(e[2], make_rel_event(input_axis::x, -2));
  EXPECT_EQ(e[3], make_rel_event(input_axis::y, 3));
  // Movement is reported every time, buttons once.
  e = feed(d, reloco::array<std::uint8_t, 3>{0x05, 0xFE, 0});
  ASSERT_EQ(e.size(), 2u);
  EXPECT_EQ(e[0], make_rel_event(input_axis::x, -2));
}

// A wireless receiver's mouse interface: report 1 has 5 buttons, 12-bit X and Y, a wheel and a tilt; report 2 a key
// bitmap; report 3 media keys, which are skipped.
constexpr reloco::array<std::uint8_t, 126> combo_descriptor{
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x05,
    0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x03, 0x81, 0x01, 0x05, 0x01,
    0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, 0x75, 0x0C, 0x95, 0x02, 0x81, 0x06, 0x09, 0x38,
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0x05, 0x0C, 0x0A, 0x38, 0x02, 0x81, 0x06, 0xC0,
    0xC0, 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x02, 0x05, 0x07, 0x19, 0x04, 0x29, 0x1D, 0x15, 0x00, 0x25,
    0x01, 0x75, 0x01, 0x95, 0x1A, 0x81, 0x02, 0x95, 0x06, 0x81, 0x01, 0xC0, 0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,
    0x85, 0x03, 0x19, 0x00, 0x2A, 0x3C, 0x02, 0x15, 0x00, 0x26, 0x3C, 0x02, 0x95, 0x01, 0x75, 0x10, 0x81, 0xC0};

TEST(HidReport, NumberedReports) {
  hid_decoder<> d;
  // The last Input item's data byte was left out above on purpose: a cut-off descriptor is refused.
  EXPECT_EQ(d.parse(bytes(combo_descriptor.as_span()).first(125)).error(), reloco::error::invalid_argument);
  reloco::array<std::uint8_t, 127> whole{};
  for (std::size_t i = 0; i < 125; ++i)
    whole[i] = combo_descriptor[i];
  whole[125] = 0x00;
  whole[126] = 0xC0;
  ASSERT_TRUE(d.parse(whole.as_span()));
  EXPECT_TRUE(d.numbered());
  EXPECT_EQ(d.max_input_size(), 7u);
  EXPECT_TRUE(d.capabilities().has(input_class::mouse));
  EXPECT_TRUE(d.capabilities().has(input_class::keyboard));

  // x = -1 (0xFFF), y = 0x123 (12 bits each), wheel -1, tilt 1, button 5
  events e = feed(d, reloco::array<std::uint8_t, 7>{1, 0x10, 0xFF, 0x3F, 0x12, 0xFF, 0x01});
  ASSERT_EQ(e.size(), 6u);
  EXPECT_EQ(e[0], make_button_event(input_button::forward, true));
  EXPECT_EQ(e[1], make_rel_event(input_axis::x, -1));
  EXPECT_EQ(e[2], make_rel_event(input_axis::y, 0x123));
  EXPECT_EQ(e[3], make_rel_event(input_axis::wheel, -1));
  EXPECT_EQ(e[4], make_rel_event(input_axis::hwheel, 1));

  e = feed(d, reloco::array<std::uint8_t, 5>{2, 0x01, 0, 0, 0x02}); // a and z
  ASSERT_EQ(e.size(), 3u);
  EXPECT_EQ(e[0], key(0x04, true));
  EXPECT_EQ(e[1], key(0x1D, true));
  EXPECT_TRUE(feed(d, reloco::array<std::uint8_t, 7>{1, 0x10, 0, 0, 0, 0, 0}).empty()); // the keys stay down
  EXPECT_TRUE(feed(d, reloco::array<std::uint8_t, 3>{3, 0xE9, 0}).empty());
  EXPECT_TRUE(feed(d, reloco::array<std::uint8_t, 3>{9, 0xFF, 0xFF}).empty());
}

// QEMU's usb-tablet.
constexpr reloco::array<std::uint8_t, 74> tablet_descriptor{
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25,
    0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x03, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31,
    0x15, 0x00, 0x26, 0xFF, 0x7F, 0x35, 0x00, 0x46, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0x05, 0x01, 0x09,
    0x38, 0x15, 0x81, 0x25, 0x7F, 0x35, 0x00, 0x45, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0, 0xC0};

TEST(HidReport, Tablet) {
  hid_decoder<> d;
  ASSERT_TRUE(d.parse(tablet_descriptor.as_span()));
  EXPECT_TRUE(d.capabilities().has(input_class::tablet));
  EXPECT_FALSE(d.capabilities().has(input_class::mouse));
  const auto range = d.abs_info(input_axis::y);
  ASSERT_TRUE(range);
  EXPECT_EQ(range->minimum, 0);
  EXPECT_EQ(range->maximum, 0x7FFF);
  EXPECT_EQ(d.abs_info(input_axis::wheel).error(), reloco::error::not_found);
  events e = feed(d, reloco::array<std::uint8_t, 6>{0, 0x34, 0x12, 0, 0, 0});
  ASSERT_EQ(e.size(), 3u); // the first position is reported even if it is 0
  EXPECT_EQ(e[0], make_abs_event(input_axis::x, 0x1234));
  EXPECT_EQ(e[1], make_abs_event(input_axis::y, 0));
  e = feed(d, reloco::array<std::uint8_t, 6>{0, 0x34, 0x12, 5, 0, 0});
  ASSERT_EQ(e.size(), 2u);
  EXPECT_EQ(e[0], make_abs_event(input_axis::y, 5));
  // A report that ends early gives what it has.
  e = feed(d, reloco::array<std::uint8_t, 3>{1, 0x35, 0x12});
  ASSERT_EQ(e.size(), 3u);
  EXPECT_EQ(e[1], make_abs_event(input_axis::x, 0x1235));
}

// Two sticks with a one-byte maximum of 255, a hat switch and 12 buttons.
constexpr reloco::array<std::uint8_t, 58> gamepad_descriptor{
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x15, 0x00, 0x25, 0xFF, 0x75, 0x08, 0x95, 0x04, 0x09,
    0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x81, 0x02, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01,
    0x09, 0x39, 0x81, 0x42, 0x05, 0x09, 0x19, 0x01, 0x29, 0x0C, 0x25, 0x01, 0x75, 0x01, 0x95,
    0x0C, 0x81, 0x02, 0x06, 0x00, 0xFF, 0x09, 0x20, 0x95, 0x08, 0x81, 0x02, 0xC0};

TEST(HidReport, Gamepad) {
  hid_decoder<> d;
  ASSERT_TRUE(d.parse(gamepad_descriptor.as_span()));
  EXPECT_EQ(d.capabilities().classes, static_cast<std::uint32_t>(input_class::gamepad));
  events e = feed(d, reloco::array<std::uint8_t, 7>{0x80, 0xFF, 0x80, 0x80, 0x18, 0x00, 0});
  ASSERT_EQ(e.size(), 6u);
  EXPECT_EQ(e[1], make_abs_event(input_axis::y, 255));
  EXPECT_EQ(e[3], make_abs_event(input_axis::rz, 0x80));
  EXPECT_EQ(e[4], make_button_event(input_button::gamepad_a, true));                  // hat 8: centred
  e = feed(d, reloco::array<std::uint8_t, 7>{0x80, 0xFF, 0x80, 0x80, 0x01, 0x00, 0}); // up and right
  ASSERT_EQ(e.size(), 4u);
  EXPECT_EQ(e[0], make_button_event(input_button::dpad_up, true));
  EXPECT_EQ(e[1], make_button_event(input_button::dpad_right, true));
  EXPECT_EQ(e[2], make_button_event(input_button::gamepad_a, false));
  e = feed(d, reloco::array<std::uint8_t, 7>{0x80, 0xFF, 0x80, 0x80, 0x07, 0x00, 0}); // up and left
  ASSERT_EQ(e.size(), 3u);
  EXPECT_EQ(e[0], make_button_event(input_button::dpad_right, false));
  EXPECT_EQ(e[1], make_button_event(input_button::dpad_left, true));
}

TEST(HidReport, RefusesWhatItCannotRead) {
  hid_decoder<> d;
  EXPECT_EQ(d.parse(bytes()).error(), reloco::error::unsupported_operation);
  constexpr reloco::array<std::uint8_t, 11> vendor{0x06, 0x00, 0xFF, 0x09, 0x01, 0x75, 0x08, 0x95, 0x08, 0x81, 0x02};
  EXPECT_EQ(d.parse(vendor.as_span()).error(), reloco::error::unsupported_operation);
  constexpr reloco::array<std::uint8_t, 1> unopened{0xC0};
  EXPECT_EQ(d.parse(unopened.as_span()).error(), reloco::error::invalid_argument);
  constexpr reloco::array<std::uint8_t, 12> huge{0x05, 0x07, 0x77, 0xFF, 0xFF, 0xFF,
                                                 0xFF, 0x96, 0xFF, 0xFF, 0x81, 0x02};
  EXPECT_EQ(d.parse(huge.as_span()).error(), reloco::error::invalid_argument);
  hid_decoder<2> small;
  EXPECT_EQ(small.parse(gamepad_descriptor.as_span()).error(), reloco::error::capacity_exceeded);
  EXPECT_EQ(small.capabilities().classes, 0u);
}

// Limits from one end of the numbers to the other: their differences do not fit in 32 bits.
TEST(HidReport, LimitsMayBeExtreme) {
  hid_decoder<> keys;
  constexpr reloco::array<std::uint8_t, 24> list{0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07,
                                                 0x17, 0x00, 0x00, 0x00, 0x80, 0x25, 0x65, 0x19,
                                                 0x00, 0x29, 0x65, 0x75, 0x20, 0x95, 0x01, 0x81};
  reloco::array<std::uint8_t, 26> descriptor{};
  for (std::size_t i = 0; i < list.size(); ++i)
    descriptor[i] = list[i];
  ASSERT_TRUE(keys.parse(descriptor.as_span()));
  unsigned seen = 0;
  const auto count = [](unsigned &n) { return [&n](const input_event &) noexcept { ++n; }; };
  constexpr reloco::array<std::uint8_t, 4> largest{0xFF, 0xFF, 0xFF, 0x7F};
  keys.decode(largest.as_span(), count(seen));
  EXPECT_EQ(seen, 0u) << "no such key";

  hid_decoder<> stick;
  constexpr reloco::array<std::uint8_t, 24> hat{0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x09, 0x39, 0x17, 0x00, 0x00, 0x00,
                                                0x80, 0x27, 0xFF, 0xFF, 0xFF, 0x7F, 0x75, 0x20, 0x95, 0x01, 0x81, 0x02};
  ASSERT_TRUE(stick.parse(hat.as_span()));
  stick.decode(largest.as_span(), count(seen));
  EXPECT_EQ(seen, 0u) << "no such direction";
}

// Whatever a device sends, the decoder stays within its bounds and its events within their ranges.
TEST(HidReport, SurvivesGarbage) {
  std::uint32_t seed = 1;
  auto next = [&seed]() noexcept {
    seed = seed * 1664525u + 1013904223u;
    return static_cast<std::uint8_t>(seed >> 24);
  };
  unsigned parsed = 0;
  for (unsigned round = 0; round < 20000; ++round) {
    hid_decoder<> d;
    reloco::array<std::uint8_t, 74> descriptor = tablet_descriptor;
    if (round % 2 != 0)
      for (std::size_t i = 0; i < 63; ++i)
        descriptor[i] = hid::boot_keyboard_descriptor[i];
    for (unsigned i = 0; i < 3; ++i)
      descriptor[next() % 63u] = next();
    if (!d.parse(bytes(descriptor.as_span()).first(round % 2 != 0 ? 63 : 74)))
      continue;
    ++parsed;
    for (unsigned r = 0; r < 4; ++r) {
      reloco::array<std::uint8_t, 16> report{};
      for (std::uint8_t &b : report)
        b = next();
      d.decode(bytes(report.as_span()).first(next() % 17u), [](const input_event &e) noexcept {
        if (e.type == input_event_type::key) {
          EXPECT_LE(e.code, 0xFF);
        }
      });
    }
  }
  EXPECT_GT(parsed, 1000u);
}

} // namespace
