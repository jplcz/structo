// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// What is typed or sent to a machine's console: the terminal emulator, and the boot prompt's command lines and
// expressions.
//
// Input: one byte that picks which, one that says where the text is cut in two, then the text.
// Checks beyond "no crash": the cursor stays on the screen; words lie in their line; the text in two halves shows what
// it shows in one piece.

#include "fuzz_common.hpp"

#include <structo/bootldr/cmdline.hpp>
#include <structo/hw/console_ref.hpp>
#include <structo/hw/vt100.hpp>

#include <string>
#include <vector>

namespace {

using reloco::span;
using reloco::string_view;
using structo_fuzz::check;

constexpr std::size_t width = 20, height = 6;
struct screen {
  reloco::array<structo::hw::console_cell, width * height> cells{};
};

} // namespace

template <> struct structo::hw::console_traits<screen> {
  static void put_cell(screen &s, std::size_t x, std::size_t y, char ch, console_color fg, console_color bg) noexcept {
    structo_fuzz::check(x < width && y < height, "a cell is on the screen");
    s.cells[y * width + x] = {ch, fg, bg};
  }
  static result<console_cell> get_cell(const screen &s, std::size_t x, std::size_t y) noexcept {
    structo_fuzz::check(x < width && y < height, "a cell is on the screen");
    return s.cells[y * width + x];
  }
  static std::size_t columns(const screen &) noexcept { return width; }
  static std::size_t rows(const screen &) noexcept { return height; }
};

namespace {

void show(string_view text, std::size_t half) {
  screen a, b;
  structo::hw::vt100_terminal one{structo::hw::console_ref(a)}, two{structo::hw::console_ref(b)};
  one.feed(text);
  two.feed(text.substr(0, half));
  two.feed(text.substr(half));
  check(one.console().cursor_x() <= width && one.console().cursor_y() < height, "the cursor stays on the screen");
  check(one.console().cursor_x() == two.console().cursor_x() && one.console().cursor_y() == two.console().cursor_y(),
        "two halves move the cursor as the whole does");
  for (std::size_t i = 0; i < a.cells.size(); ++i)
    check(a.cells[i] == b.cells[i], "two halves show what the whole does");
}

void type(string_view text) {
  std::vector<char> line(text.begin(), text.end());
  reloco::array<structo::bootldr::command_word, 8> words{};
  if (const auto n = structo::bootldr::split_command_line(line, words)) {
    check(*n <= words.size(), "there are no more words than fit");
    for (std::size_t i = 0; i < *n; ++i)
      structo_fuzz::touch(words[i].in(string_view(span<const char>(line))));
  }
  (void)structo::bootldr::parse_number(text);
  (void)structo::bootldr::evaluate_expression(
      text,
      [](string_view name) noexcept -> reloco::result<string_view> {
        if (name == "x")
          return string_view("0x10");
        return reloco::unexpected(reloco::error::not_found);
      },
      [](string_view, span<const std::uint64_t> args) noexcept -> reloco::result<std::uint64_t> {
        return args.size();
      });
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  const std::uint8_t pick = in.byte();
  const std::size_t half = in.byte();
  const string_view text = string_view::from_bytes(in.rest());
  if (pick % 2 == 0)
    show(text, half < text.size() ? half : text.size());
  else
    type(text);
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
