// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file cp437.hpp
 * @brief Code page 437, the PC's text-mode character set (the VGA ROM font, most 8x8/8x16 font ROM dumps), as
 * Unicode: `console_unicode_from_cp437(byte)` and `console_cp437_from_unicode(code point)`.
 *
 * Every byte round-trips: `console_cp437_from_unicode(console_unicode_from_cp437(b)) == b` (byte 0 aside, which
 * reads as a space). Characters CP437 lacks become the nearest it has (rounded corners as square ones, heavy lines
 * as light ones, ...), then an ASCII look-alike (`console_ascii_lookalike`), then `?`.
 *
 * `vga_text_console` uses it to show rich cells (`console_ref::put_rich`) with the font's own box drawing, shades
 * and accented letters.
 */

#include "console_ref.hpp"

#include <reloco/array.hpp>

#include <cstddef>
#include <cstdint>

namespace structo {
namespace hw {

namespace detail {

// 0x80 to 0xFF.
inline constexpr reloco::array<char32_t, 128> cp437_high{
    {U'Ç', U'ü', U'é', U'â', U'ä', U'à', U'å', U'ç', U'ê', U'ë', U'è', U'ï', U'î', U'ì', U'Ä', U'Å', U'É', U'æ', U'Æ',
     U'ô', U'ö', U'ò', U'û', U'ù', U'ÿ', U'Ö', U'Ü', U'¢', U'£', U'¥', U'₧', U'ƒ', U'á', U'í', U'ó', U'ú', U'ñ', U'Ñ',
     U'ª', U'º', U'¿', U'⌐', U'¬', U'½', U'¼', U'¡', U'«', U'»', U'░', U'▒', U'▓', U'│', U'┤', U'╡', U'╢', U'╖', U'╕',
     U'╣', U'║', U'╗', U'╝', U'╜', U'╛', U'┐', U'└', U'┴', U'┬', U'├', U'─', U'┼', U'╞', U'╟', U'╚', U'╔', U'╩', U'╦',
     U'╠', U'═', U'╬', U'╧', U'╨', U'╤', U'╥', U'╙', U'╘', U'╒', U'╓', U'╫', U'╪', U'┘', U'┌', U'█', U'▄', U'▌', U'▐',
     U'▀', U'α', U'ß', U'Γ', U'π', U'Σ', U'σ', U'µ', U'τ', U'Φ', U'Θ', U'Ω', U'δ', U'∞', U'φ', U'ε', U'∩', U'≡', U'±',
     U'≥', U'≤', U'⌠', U'⌡', U'÷', U'≈', U'°', U'∙', U'·', U'√', U'ⁿ', U'²', U'■', U' '}};

// The glyphs of 0x01 to 0x1F.
inline constexpr reloco::array<char32_t, 31> cp437_low{
    {U'☺', U'☻', U'♥', U'♦', U'♣', U'♠', U'•', U'◘', U'○', U'◙', U'♂', U'♀', U'♪', U'♫', U'☼', U'►',
     U'◄', U'↕', U'‼', U'¶', U'§', U'▬', U'↨', U'↑', U'↓', U'→', U'←', U'∟', U'↔', U'▲', U'▼'}};

struct cp437_alias {
  char32_t from;
  char32_t to;
};

// Characters CP437 lacks, drawn as the nearest it has.
inline constexpr reloco::array<cp437_alias, 18> cp437_aliases{{{U'╭', U'┌'},
                                                               {U'╮', U'┐'},
                                                               {U'╯', U'┘'},
                                                               {U'╰', U'└'},
                                                               {U'━', U'─'},
                                                               {U'┃', U'│'},
                                                               {U'┏', U'┌'},
                                                               {U'┓', U'┐'},
                                                               {U'┗', U'└'},
                                                               {U'┛', U'┘'},
                                                               {U'╋', U'┼'},
                                                               {U'▶', U'►'},
                                                               {U'◀', U'◄'},
                                                               {U'◆', U'♦'},
                                                               {U'✓', U'√'},
                                                               {U'…', U'∙'},
                                                               {U'•', U'•'},
                                                               {U'�', U'?'}}};

} // namespace detail

/** @brief The Unicode character code page 437 shows for byte @p b (byte 0 is a space). */
[[nodiscard]] constexpr char32_t console_unicode_from_cp437(unsigned char b) noexcept {
  if (b == 0) {
    return U' ';
  }
  if (b < 0x20) {
    return detail::cp437_low[b - 1U];
  }
  if (b < 0x7F) {
    return b;
  }
  if (b == 0x7F) {
    return U'⌂';
  }
  return detail::cp437_high[b - 0x80U];
}

/** @brief The code page 437 byte showing @p cp, or the nearest CP437 has (see the file docs). */
[[nodiscard]] constexpr char console_cp437_from_unicode(char32_t cp) noexcept {
  if (cp >= 0x20 && cp < 0x7F) {
    return static_cast<char>(cp);
  }
  for (const detail::cp437_alias &a : detail::cp437_aliases) {
    if (a.from == cp) {
      cp = a.to;
      break;
    }
  }
  if (cp >= 0x20 && cp < 0x7F) {
    return static_cast<char>(cp);
  }
  if (cp == U'⌂') {
    return '\x7f';
  }
  for (std::size_t i = 0; i < detail::cp437_high.size(); ++i) {
    if (detail::cp437_high[i] == cp) {
      return static_cast<char>(static_cast<unsigned char>(0x80U + i));
    }
  }
  for (std::size_t i = 0; i < detail::cp437_low.size(); ++i) {
    if (detail::cp437_low[i] == cp) {
      return static_cast<char>(static_cast<unsigned char>(1U + i));
    }
  }
  return console_ascii_lookalike(cp);
}

/** @brief @p c as a code page 437 cell: the CP437 glyph, the nearest of the 16 colours (`console_legacy_cell`). */
[[nodiscard]] constexpr console_cell console_cp437_cell(const console_rich_cell &c) noexcept {
  console_cell out = console_legacy_cell(c);
  out.ch = c.width == 0 ? ' ' : console_cp437_from_unicode(c.ch);
  return out;
}

/** @brief A code page 437 cell as a rich cell: the glyph as Unicode, the colours as palette entries. */
[[nodiscard]] constexpr console_rich_cell console_rich_of_cp437(const console_cell &c) noexcept {
  console_rich_cell out = console_rich_of(c);
  out.ch = console_unicode_from_cp437(static_cast<unsigned char>(c.ch));
  return out;
}

} // namespace hw
} // namespace structo
