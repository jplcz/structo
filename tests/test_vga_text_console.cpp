// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <structo/hw/vga_text_console.hpp>
#include <structo/hw/vt100.hpp>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>

// Test fixtures index raw buffers freely; bounds are checked by the assertions.

using namespace structo::hw;

namespace {

constexpr std::size_t kCols = 10;
constexpr std::size_t kRows = 5;

} // namespace

TEST(VgaTextConsoleTest, TryCreateFailsOnZeroDimensionsOrTooSmallBuffer) {
  reloco::array<std::byte, kCols * kRows * 2> storage;
  reloco::span<std::byte> buf(storage);

  EXPECT_FALSE(vga_text_console::try_create(buf, 0, kRows));
  EXPECT_FALSE(vga_text_console::try_create(buf, kCols, 0));

  auto too_small = vga_text_console::try_create(buf.first(4), kCols, kRows);
  ASSERT_FALSE(too_small);
  EXPECT_EQ(too_small.error(), reloco::error::out_of_range);

  auto ok = vga_text_console::try_create(buf, kCols, kRows);
  ASSERT_TRUE(ok);
  EXPECT_EQ(ok->columns(), kCols);
  EXPECT_EQ(ok->rows(), kRows);
}

TEST(VgaTextConsoleTest, PutAndGetCellRoundTripsCharAndPackedAttribute) {
  reloco::array<std::byte, kCols * kRows * 2> storage{};
  auto console = vga_text_console::try_create(reloco::span<std::byte>(storage), kCols, kRows);
  ASSERT_TRUE(console);

  console->put_cell(2, 1, 'Q', console_color::yellow, console_color::blue);
  console_cell c = console->get_cell(2, 1);
  EXPECT_EQ(c.ch, 'Q');
  EXPECT_EQ(c.fg, console_color::yellow);
  EXPECT_EQ(c.bg, console_color::blue);

  // Raw buffer layout: code point byte, then packed attribute byte
  // (bits 3-0 fg, bits 6-4 bg).
  std::size_t cell_offset = (1 * kCols + 2) * 2;
  EXPECT_EQ(static_cast<char>(storage[cell_offset]), 'Q');
  std::uint8_t attr = static_cast<std::uint8_t>(storage[cell_offset + 1]);
  EXPECT_EQ(attr & 0x0F, static_cast<std::uint8_t>(console_color::yellow));
  EXPECT_EQ((attr >> 4) & 0x07, static_cast<std::uint8_t>(console_color::blue));
}

TEST(VgaTextConsoleTest, BackgroundColorIsMaskedToThreeBitsPerVgaConvention) {
  reloco::array<std::byte, kCols * kRows * 2> storage{};
  auto console = vga_text_console::try_create(reloco::span<std::byte>(storage), kCols, kRows);
  ASSERT_TRUE(console);

  // `white` (0x0F) as a background: only the low 3 bits (0x07) survive.
  console->put_cell(0, 0, 'A', console_color::white, console_color::white);
  console_cell c = console->get_cell(0, 0);
  EXPECT_EQ(static_cast<std::uint8_t>(c.bg), 0x07u);
}

TEST(VgaTextConsoleTest, MoveCursorForwardsToOptionalCallbackOrIsNoOp) {
  RELOCO_UNSAFE("the sink writes through pointers to last_x and last_y, which outlive it") {
    reloco::array<std::byte, kCols * kRows * 2> storage{};
    std::size_t last_x = 999;
    std::size_t last_y = 999;
    struct sink_fn {
      std::size_t *lx;
      std::size_t *ly;
      void operator()(std::size_t x, std::size_t y) const noexcept {
        *lx = x;
        *ly = y;
      }
    } fn{&last_x, &last_y};

    auto console =
        vga_text_console::try_create(reloco::span<std::byte>(storage), kCols, kRows, vga_text_console::cursor_sink(fn));
    ASSERT_TRUE(console);
    console->move_cursor(4, 2);
    EXPECT_EQ(last_x, 4u);
    EXPECT_EQ(last_y, 2u);

    // Without a callback supplied: no-op, must not crash.
    auto no_sink = vga_text_console::try_create(reloco::span<std::byte>(storage), kCols, kRows);
    ASSERT_TRUE(no_sink);
    no_sink->move_cursor(1, 1);
  }
}

TEST(VgaTextConsoleTest, AdaptsToConsoleRefAndSupportsScrollViaGetCell) {
  reloco::array<std::byte, kCols * kRows * 2> storage{};
  auto backend = vga_text_console::try_create(reloco::span<std::byte>(storage), kCols, kRows);
  ASSERT_TRUE(backend);

  console_ref ref(*backend);
  EXPECT_EQ(ref.columns(), kCols);
  EXPECT_EQ(ref.rows(), kRows);

  ref.write("Row0\n");
  ref.write("Row1\n");
  ref.scroll_up(1, console_color::light_gray, console_color::black);

  auto c = ref.get_char(0, 0);
  ASSERT_TRUE(c);
  EXPECT_EQ(c->ch, 'R'); // "Row1" moved up to row 0 after the scroll.
}

TEST(VgaTextConsoleTest, RichCellsUseCodePage437) {
  reloco::array<std::byte, kCols * kRows * 2> storage{};
  auto backend = vga_text_console::try_create(reloco::span<std::byte>(storage), kCols, kRows);
  ASSERT_TRUE(backend);
  console_ref ref(*backend);
  EXPECT_TRUE(ref.supports_rich_cells());
  vt100_terminal term(ref);
  term.feed("\xe2\x94\x8c\xe2\x94\x80\xc3\xa9\xe2\x96\x91\x1b(0q\x1b(B"); // ┌─é░ and DEC ─
  EXPECT_EQ(backend->get_cell(0, 0).ch, '\xda');
  EXPECT_EQ(backend->get_cell(1, 0).ch, '\xc4');
  EXPECT_EQ(backend->get_cell(2, 0).ch, '\x82');
  EXPECT_EQ(backend->get_cell(3, 0).ch, '\xb0');
  EXPECT_EQ(backend->get_cell(4, 0).ch, '\xc4');
  term.feed("\x1b[H\x1b[2@"); // shifting reads the cells back: they must survive the round trip
  EXPECT_EQ(backend->get_cell(2, 0).ch, '\xda');
  EXPECT_EQ(backend->get_cell(4, 0).ch, '\x82');
  for (unsigned b = 1; b < 256; ++b) {
    EXPECT_EQ(static_cast<unsigned char>(
                  console_cp437_from_unicode(console_unicode_from_cp437(static_cast<unsigned char>(b)))),
              b);
  }
  EXPECT_EQ(console_cp437_from_unicode(U'╭'), '\xda'); // the nearest CP437 has
  EXPECT_EQ(console_cp437_from_unicode(U'中'), '?');
}
