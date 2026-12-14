// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file console_ref.hpp
 * @brief `structo::hw::console_ref`: a type-erased, non-owning handle
 * over a character-cell, 16-color text console -- the text-mode
 * counterpart of `uart_ref`/`framebuffer`, plus the
 * `console_traits<Backend>` customization point a concrete backend
 * specializes to be bindable through it.
 *
 * ## Why cursor state lives in `console_ref`, not the backend
 *
 * Real console hardware splits "where is the cursor" across two very
 * different concerns: the *logical* position text gets written at next
 * (needed for every higher-level operation: line wrap, scrolling,
 * backspace, an escape-sequence interpreter's `CUP`/`CUU`/...), and the
 * *physical* side effect of showing it (a VGA adapter's blinking CRTC
 * hardware cursor register, a framebuffer renderer drawing a cursor
 * glyph, or nothing at all for a backend with no visible cursor).
 *
 * `console_ref` owns the logical cursor position (and the "current
 * colors" new text is written with) itself, directly as members of the
 * handle -- unlike `uart_ref`/`timer_ref`, which are pure two-pointer
 * (ctx + vtable) forwarders with no state of their own. Every operation
 * that moves the cursor (`write_char`, `put`, `set_cursor`, ...) updates
 * that state locally, then -- only if the bound backend opted in by
 * implementing the optional `console_traits::move_cursor` -- forwards
 * the *new* position to the backend as a side effect, e.g. so a VGA
 * backend can poke CRTC registers 0x0E/0x0F to move the hardware
 * cursor. A backend with no hardware cursor (a software-rendered
 * framebuffer console, a test fake) simply omits `move_cursor` and
 * nothing is forwarded; `console_ref` still tracks the logical position
 * perfectly well on its own.
 *
 * This is also exactly what lets a single `vt100_terminal` (built on top
 * of `console_ref`, see `vt100.hpp`) implement cursor-movement escape
 * sequences once, generically, regardless of which concrete backend --
 * `vga_text_console` or `framebuffer_console<PixelFormat>` -- it was
 * bound to.
 *
 * ## Customizing: `console_traits<Backend>`
 *
 * A specialization must supply three mandatory functions:
 * @code
 * template <> struct structo::hw::console_traits<my_backend> {
 *   static void put_cell(my_backend &, std::size_t x, std::size_t y,
 *                        char ch, structo::hw::console_color fg, structo::hw::console_color bg) noexcept;
 *   static std::size_t columns(const my_backend &) noexcept;
 *   static std::size_t rows(const my_backend &) noexcept;
 * };
 * @endcode
 * Optionally, also `get_cell` (readback; without it,
 * `console_ref::get_char` fails with `error::unsupported_operation`),
 * `move_cursor(Backend &, std::size_t x, std::size_t y)` (hardware
 * cursor forwarding), and `set_cursor_visible(Backend &, bool)`
 * (hide/show the hardware cursor). Detected via SFINAE, the same
 * optional-member idiom `uart_traits::current_config` uses.
 *
 * ## Rich cells
 *
 * A backend that can show more than an 8-bit glyph in 16 colours (a GUI's
 * cell grid, a terminal emulator view, a framebuffer with a Unicode font)
 * may also supply
 * @code
 *   static void put_rich_cell(my_backend &, std::size_t x, std::size_t y,
 *                             const structo::hw::console_rich_cell &) noexcept;
 *   static result<structo::hw::console_rich_cell> get_rich_cell(my_backend &, std::size_t x,
 *                                                                std::size_t y) noexcept; // optional too
 * @endcode
 * A @ref console_rich_cell carries a Unicode character and its width, 256/RGB
 * colours and attributes (bold, underline, reverse, ...). `console_ref::put_rich`
 * and `get_rich` work on every backend: without `put_rich_cell` a rich cell
 * is written as its ASCII look-alike in the nearest of the 16 colours
 * (`console_legacy_cell`), and read back from `get_cell` (`console_rich_of`).
 * `vt100_terminal` draws through them, so it shows Unicode, wide characters
 * and full colour wherever the backend can. A wide character is written as
 * two cells, the second of `width == 0`; a backend writing over half of one
 * should blank the other half.
 */

#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/fmt.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace structo {

using namespace reloco;

namespace hw {

// ============================================================================
// Colors
// ============================================================================

/** @brief The classic 16-color text-console palette (CGA/EGA/VGA text
 * mode attribute colors), used for both foreground and background. */
enum class console_color : std::uint8_t {
  black = 0,
  blue,
  green,
  cyan,
  red,
  magenta,
  brown,
  light_gray,
  dark_gray,
  light_blue,
  light_green,
  light_cyan,
  light_red,
  light_magenta,
  yellow,
  white,
};

/** @brief One character cell: a glyph plus its foreground/background color. */
struct RELOCO_COPYABLE console_cell {
  char ch = ' ';
  console_color fg = console_color::light_gray;
  console_color bg = console_color::black;

  [[nodiscard]] friend constexpr bool operator==(const console_cell &a, const console_cell &b) noexcept {
    return a.ch == b.ch && a.fg == b.fg && a.bg == b.bg;
  }
  [[nodiscard]] friend constexpr bool operator!=(const console_cell &a, const console_cell &b) noexcept {
    return !(a == b);
  }
};

// ============================================================================
// Rich cells: Unicode, 256/true colour and attributes
// ============================================================================

/**
 * @brief The colour of a @ref console_rich_cell: the console's default, one of the 256 xterm palette entries
 * (ANSI order: 0 black, 1 red, 2 green, 3 yellow, 4 blue, 5 magenta, 6 cyan, 7 white, 8-15 their bright forms,
 * 16-231 the 6x6x6 cube, 232-255 grays), or 24-bit RGB.
 */
struct RELOCO_COPYABLE console_rich_color {
  enum class kind : std::uint8_t { default_color, indexed, rgb };
  kind type = kind::default_color;
  std::uint32_t value = 0; ///< The palette index, or `0xRRGGBB`.

  [[nodiscard]] static constexpr console_rich_color default_color() noexcept { return {}; }
  [[nodiscard]] static constexpr console_rich_color indexed(std::uint8_t index) noexcept {
    return {kind::indexed, index};
  }
  [[nodiscard]] static constexpr console_rich_color rgb(std::uint8_t r, std::uint8_t g, std::uint8_t b) noexcept {
    return {kind::rgb, (std::uint32_t{r} << 16U) | (std::uint32_t{g} << 8U) | b};
  }

  [[nodiscard]] friend constexpr bool operator==(const console_rich_color &a, const console_rich_color &b) noexcept {
    return a.type == b.type && a.value == b.value;
  }
  [[nodiscard]] friend constexpr bool operator!=(const console_rich_color &a, const console_rich_color &b) noexcept {
    return !(a == b);
  }
};

/** @brief Attribute bits of a @ref console_rich_cell. */
namespace console_attr {
inline constexpr std::uint16_t bold = 1U << 0U;
inline constexpr std::uint16_t dim = 1U << 1U;
inline constexpr std::uint16_t italic = 1U << 2U;
inline constexpr std::uint16_t underline = 1U << 3U;
inline constexpr std::uint16_t blink = 1U << 4U;
inline constexpr std::uint16_t reverse = 1U << 5U; ///< Draw with the colours swapped.
inline constexpr std::uint16_t strike = 1U << 6U;
} // namespace console_attr

/**
 * @brief One cell of a console that can show more than an 8-bit glyph in 16 colours: a Unicode character, its
 * width, colours and attributes. A wide character (`width == 2`) is followed by a cell of `width == 0`, its right
 * half, whose `ch` means nothing.
 */
struct RELOCO_COPYABLE console_rich_cell {
  char32_t ch = U' ';
  console_rich_color fg{};
  console_rich_color bg{};
  std::uint16_t attrs = 0; ///< `console_attr` bits.
  std::uint8_t width = 1;

  [[nodiscard]] friend constexpr bool operator==(const console_rich_cell &a, const console_rich_cell &b) noexcept {
    return a.ch == b.ch && a.fg == b.fg && a.bg == b.bg && a.attrs == b.attrs && a.width == b.width;
  }
  [[nodiscard]] friend constexpr bool operator!=(const console_rich_cell &a, const console_rich_cell &b) noexcept {
    return !(a == b);
  }
};

/**
 * @brief The columns @p cp takes on a terminal: 0 for controls and combining marks, 2 for East Asian wide
 * characters and emoji, 1 otherwise. A compact table, not full `wcwidth`: enough for CJK and the common emoji.
 */
[[nodiscard]] constexpr int console_char_width(char32_t cp) noexcept {
  if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) {
    return 0;
  }
  if (cp < 0x300) {
    return 1;
  }
  if ((cp >= 0x300 && cp <= 0x36F) || (cp >= 0x200B && cp <= 0x200F) || (cp >= 0xFE00 && cp <= 0xFE0F) ||
      (cp >= 0x20D0 && cp <= 0x20FF)) {
    return 0;
  }
  if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) || (cp >= 0x3041 && cp <= 0x33FF) ||
      (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
      (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) ||
      (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
      (cp >= 0x1F900 && cp <= 0x1F9FF) || (cp >= 0x20000 && cp <= 0x3FFFD)) {
    return 2;
  }
  return 1;
}

/**
 * @brief An ASCII look-alike for @p cp, for an 8-bit cell font: ASCII stays, box drawing becomes `-`/`|`/`+`,
 * accented Latin letters lose their accent, common punctuation maps to its ASCII form, the rest is `?`.
 */
[[nodiscard]] constexpr char console_ascii_lookalike(char32_t cp) noexcept {
  if (cp >= 0x20 && cp < 0x7F) {
    return static_cast<char>(cp);
  }
  if (cp >= 0x2500 && cp <= 0x257F) {
    switch (cp) {
    case 0x2500:
    case 0x2501:
    case 0x2504:
    case 0x2505:
    case 0x2508:
    case 0x2509:
    case 0x254C:
    case 0x254D:
    case 0x2550:
    case 0x2574:
    case 0x2576:
    case 0x2578:
    case 0x257A:
    case 0x257C:
    case 0x257E:
      return '-';
    case 0x2502:
    case 0x2503:
    case 0x2506:
    case 0x2507:
    case 0x250A:
    case 0x250B:
    case 0x254E:
    case 0x254F:
    case 0x2551:
    case 0x2575:
    case 0x2577:
    case 0x2579:
    case 0x257B:
    case 0x257D:
    case 0x257F:
      return '|';
    case 0x2571:
      return '/';
    case 0x2572:
      return '\\';
    case 0x2573:
      return 'X';
    default:
      return '+';
    }
  }
  if (cp >= 0x2580 && cp <= 0x259F) {
    return (cp == 0x2591 || cp == 0x2592) ? ':' : '#';
  }
  if (cp >= 0xC0 && cp <= 0xFF) {
    constexpr reloco::string_view latin1("AAAAAAACEEEEIIIIDNOOOOO*OUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty");
    return latin1[cp - 0xC0];
  }
  switch (cp) {
  case 0xA0:
    return ' ';
  case 0xA9:
    return 'c';
  case 0xB0:
    return 'o';
  case 0xB7:
    return '.';
  case 0x104:
    return 'A';
  case 0x105:
    return 'a';
  case 0x106:
    return 'C';
  case 0x107:
    return 'c';
  case 0x118:
    return 'E';
  case 0x119:
    return 'e';
  case 0x141:
    return 'L';
  case 0x142:
    return 'l';
  case 0x143:
    return 'N';
  case 0x144:
    return 'n';
  case 0x15A:
    return 'S';
  case 0x15B:
    return 's';
  case 0x179:
  case 0x17B:
    return 'Z';
  case 0x17A:
  case 0x17C:
    return 'z';
  case 0x2013:
  case 0x2014:
  case 0x2212:
    return '-';
  case 0x2018:
  case 0x2019:
    return '\'';
  case 0x201C:
  case 0x201D:
    return '"';
  case 0x2022:
  case 0x25CF:
    return '*';
  case 0x2026:
    return '.';
  case 0x2190:
  case 0x25C0:
  case 0x25C4:
    return '<';
  case 0x2191:
  case 0x25B2:
    return '^';
  case 0x2192:
  case 0x25B6:
  case 0x25BA:
    return '>';
  case 0x279C:
    return '>'; // zsh/oh-my-zsh prompt arrow
  case 0x2193:
  case 0x25BC:
    return 'v';
  case 0x20AC:
    return 'E';
  default:
    return '?';
  }
}

namespace detail {

struct console_rgb {
  int r{}, g{}, b{};
};

// ANSI 0-7 -> console_color, standard intensity and bright.
inline constexpr reloco::array<console_color, 8> console_ansi_dark{
    console_color::black, console_color::red,     console_color::green, console_color::brown,
    console_color::blue,  console_color::magenta, console_color::cyan,  console_color::light_gray};
inline constexpr reloco::array<console_color, 8> console_ansi_bright{
    console_color::dark_gray,  console_color::light_red,     console_color::light_green, console_color::yellow,
    console_color::light_blue, console_color::light_magenta, console_color::light_cyan,  console_color::white};

// RGB of each console_color, in enum order (CGA/VGA palette).
inline constexpr reloco::array<console_rgb, 16> console_palette{{{0, 0, 0},
                                                                 {0, 0, 170},
                                                                 {0, 170, 0},
                                                                 {0, 170, 170},
                                                                 {170, 0, 0},
                                                                 {170, 0, 170},
                                                                 {170, 85, 0},
                                                                 {170, 170, 170},
                                                                 {85, 85, 85},
                                                                 {85, 85, 255},
                                                                 {85, 255, 85},
                                                                 {85, 255, 255},
                                                                 {255, 85, 85},
                                                                 {255, 85, 255},
                                                                 {255, 255, 85},
                                                                 {255, 255, 255}}};

} // namespace detail

/** @brief The `console_color` closest to the RGB colour @p r, @p g, @p b. */
[[nodiscard]] constexpr console_color console_nearest_color(int r, int g, int b) noexcept {
  std::size_t best = 0;
  int best_d = 0x7fffffff;
  for (std::size_t i = 0; i < 16; ++i) {
    const int dr = r - detail::console_palette[i].r;
    const int dg = g - detail::console_palette[i].g;
    const int db = b - detail::console_palette[i].b;
    const int d = dr * dr + dg * dg + db * db;
    if (d < best_d) {
      best_d = d;
      best = i;
    }
  }
  return static_cast<console_color>(best);
}

/** @brief The `console_color` for xterm palette entry @p n (0-255): exact for 0-15, the nearest for the rest. */
[[nodiscard]] constexpr console_color console_color_from_256(std::uint32_t n) noexcept {
  if (n < 8) {
    return detail::console_ansi_dark[n];
  }
  if (n < 16) {
    return detail::console_ansi_bright[n - 8];
  }
  if (n < 232) {
    const int v = static_cast<int>(n) - 16;
    const auto level = [](int c) constexpr noexcept { return c == 0 ? 0 : 55 + 40 * c; };
    return console_nearest_color(level(v / 36), level((v / 6) % 6), level(v % 6));
  }
  const int gray = 8 + 10 * (static_cast<int>(n > 255 ? 255 : n) - 232);
  return console_nearest_color(gray, gray, gray);
}

/** @brief The `console_color` for @p c; the default colour is @p fallback. */
[[nodiscard]] constexpr console_color console_color_of(const console_rich_color &c, console_color fallback) noexcept {
  switch (c.type) {
  case console_rich_color::kind::indexed:
    return console_color_from_256(c.value);
  case console_rich_color::kind::rgb:
    return console_nearest_color(static_cast<int>((c.value >> 16U) & 0xFFU), static_cast<int>((c.value >> 8U) & 0xFFU),
                                 static_cast<int>(c.value & 0xFFU));
  case console_rich_color::kind::default_color:
    break;
  }
  return fallback;
}

/** @brief The xterm palette index of @p c (the VGA order swaps red and blue). */
[[nodiscard]] constexpr std::uint8_t console_color_index(console_color c) noexcept {
  const auto v = static_cast<unsigned>(c);
  return static_cast<std::uint8_t>((v & 8U) | ((v & 1U) << 2U) | (v & 2U) | ((v & 4U) >> 2U));
}

/**
 * @brief @p c as a 16-colour, 8-bit cell: an ASCII look-alike (the right half of a wide character is a space),
 * the nearest colours (the defaults light gray on black; bold brightens palette colours 0-7), swapped for reverse.
 */
[[nodiscard]] constexpr console_cell console_legacy_cell(const console_rich_cell &c) noexcept {
  console_color fg = console_color_of(c.fg, console_color::light_gray);
  if ((c.attrs & console_attr::bold) != 0 && c.fg.type == console_rich_color::kind::indexed && c.fg.value < 8) {
    fg = detail::console_ansi_bright[c.fg.value];
  }
  const console_color bg = console_color_of(c.bg, console_color::black);
  const char ch = c.width == 0 ? ' ' : console_ascii_lookalike(c.ch);
  if ((c.attrs & console_attr::reverse) != 0) {
    return {ch, bg, fg};
  }
  return {ch, fg, bg};
}

/** @brief @p c as a rich cell: the byte as a character, the colours as palette entries. */
[[nodiscard]] constexpr console_rich_cell console_rich_of(const console_cell &c) noexcept {
  console_rich_cell r;
  r.ch = static_cast<unsigned char>(c.ch);
  r.fg = console_rich_color::indexed(console_color_index(c.fg));
  r.bg = console_rich_color::indexed(console_color_index(c.bg));
  return r;
}

// ============================================================================
// Customization Point
// ============================================================================

/**
 * @brief Opt-in customization point describing how to read/write cells
 * of a concrete text-console backend, through @ref console_ref.
 * Intentionally left undefined for any `Backend` that hasn't been
 * adapted. See the @file-level docs above for the required/optional
 * member list.
 */
template <typename Backend> struct console_traits;

namespace detail {

template <typename Backend, typename = void> struct has_console_traits : std::false_type {};

template <typename Backend>
struct has_console_traits<
    Backend, std::void_t<decltype(console_traits<Backend>::put_cell), decltype(console_traits<Backend>::columns),
                         decltype(console_traits<Backend>::rows)>> : std::true_type {};

template <typename Traits, typename = void> struct console_has_get_cell : std::false_type {};
template <typename Traits>
struct console_has_get_cell<Traits, std::void_t<decltype(Traits::get_cell)>> : std::true_type {};

template <typename Traits, typename = void> struct console_has_put_rich_cell : std::false_type {};
template <typename Traits>
struct console_has_put_rich_cell<Traits, std::void_t<decltype(Traits::put_rich_cell)>> : std::true_type {};

template <typename Traits, typename = void> struct console_has_get_rich_cell : std::false_type {};
template <typename Traits>
struct console_has_get_rich_cell<Traits, std::void_t<decltype(Traits::get_rich_cell)>> : std::true_type {};

template <typename Traits, typename = void> struct console_has_move_cursor : std::false_type {};
template <typename Traits>
struct console_has_move_cursor<Traits, std::void_t<decltype(Traits::move_cursor)>> : std::true_type {};

template <typename Traits, typename = void> struct console_has_set_cursor_visible : std::false_type {};
template <typename Traits>
struct console_has_set_cursor_visible<Traits, std::void_t<decltype(Traits::set_cursor_visible)>> : std::true_type {};

} // namespace detail

// ============================================================================
// Type-Erased Console Handle
// ============================================================================

/**
 * @brief Type-erased, non-owning handle over a character-cell, 16-color
 * text console, for whatever concrete backend it is bound to -- plus
 * the logical cursor position and "current colors" state described in
 * the @file-level docs above, owned directly by this handle.
 *
 * Default-constructed (or copied from a default-constructed) refs are
 * *unbound*: every operation that reaches the backend fails with
 * `error::unsupported_operation` rather than trapping, mirroring
 * `uart_ref`'s null-safety convention. `columns()`/`rows()` report `0`
 * when unbound.
 */
class RELOCO_POINTER console_ref {
public:
  /** @brief Fixed, per-bound-backend-type dispatch table. */
  struct vtable {
    void (*put_cell)(void *ctx, std::size_t x, std::size_t y, char ch, console_color fg, console_color bg) noexcept {};
    result<console_cell> (*get_cell)(void *ctx, std::size_t x, std::size_t y) noexcept {};
    std::size_t (*columns)(void *ctx) noexcept {};
    std::size_t (*rows)(void *ctx) noexcept {};
    void (*move_cursor)(void *ctx, std::size_t x, std::size_t y) noexcept {};
    void (*set_cursor_visible)(void *ctx, bool visible) noexcept {};
    void (*put_rich_cell)(void *ctx, std::size_t x, std::size_t y, const console_rich_cell &cell) noexcept {};
    result<console_rich_cell> (*get_rich_cell)(void *ctx, std::size_t x, std::size_t y) noexcept {};
    bool rich = false; ///< The backend has `put_rich_cell`.
  };

  /** @brief Constructs an unbound ref. */
  constexpr console_ref() noexcept = default;

  /**
   * @brief Binds this ref to an existing, adapted backend. The cursor
   * is reset to `(0, 0)` and colors to `light_gray` on `black`.
   * @tparam Backend Concrete backend type, deduced. Must have a
   * @ref console_traits specialization.
   * @param b Backend to bind. Must outlive this handle and every copy
   * of it. Marked `explicit`: binding a backend is always a deliberate
   * step, never an implicit conversion.
   */
  template <typename Backend, std::enable_if_t<detail::has_console_traits<Backend>::value, int> = 0>
  constexpr explicit console_ref(Backend &b RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ctx_(std::addressof(b)), vtbl_(&s_vtbl<Backend>) {}

  /** @brief Rejects rvalue/temporary backend bindings. */
  template <typename Backend, std::enable_if_t<!std::is_lvalue_reference_v<Backend>, int> = 0>
  console_ref(Backend &&) = delete;

  /** @brief Whether this ref is bound to a backend. */
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return vtbl_ != nullptr; }

  /** @brief Number of character columns, `0` if unbound. */
  [[nodiscard]] std::size_t columns() const noexcept { return vtbl_ != nullptr ? vtbl_->columns(ctx_) : 0; }

  /** @brief Number of character rows, `0` if unbound. */
  [[nodiscard]] std::size_t rows() const noexcept { return vtbl_ != nullptr ? vtbl_->rows(ctx_) : 0; }

  // --------------------------------------------------------------------
  // Current colors (used by write_char/put/write; does not touch any
  // already-written cell).
  // --------------------------------------------------------------------

  [[nodiscard]] constexpr console_color foreground() const noexcept { return fg_; }
  [[nodiscard]] constexpr console_color background() const noexcept { return bg_; }

  constexpr void set_colors(console_color fg, console_color bg) noexcept {
    fg_ = fg;
    bg_ = bg;
  }

  // --------------------------------------------------------------------
  // Cursor (logical position owned here; forwarded to the backend's
  // optional hardware cursor on every change).
  // --------------------------------------------------------------------

  [[nodiscard]] constexpr std::size_t cursor_x() const noexcept { return cursor_x_; }
  [[nodiscard]] constexpr std::size_t cursor_y() const noexcept { return cursor_y_; }

  /** @brief Moves the logical cursor to `(x, y)`, clamped to
   * `[0, columns()) x [0, rows())` (a no-op coordinate if the console
   * is unbound or has zero columns/rows). Forwards the new position to
   * the backend's optional hardware cursor, if implemented. */
  void set_cursor(std::size_t x, std::size_t y) noexcept {
    const std::size_t cols = columns();
    const std::size_t r = rows();
    cursor_x_ = (cols == 0) ? 0 : (x >= cols ? cols - 1 : x);
    cursor_y_ = (r == 0) ? 0 : (y >= r ? r - 1 : y);
    if (vtbl_ != nullptr) {
      vtbl_->move_cursor(ctx_, cursor_x_, cursor_y_);
    }
  }

  /** @brief Shows/hides the hardware cursor, if the backend implements
   * the optional `set_cursor_visible`; otherwise a no-op. */
  void set_cursor_visible(bool visible) noexcept {
    if (vtbl_ != nullptr) {
      vtbl_->set_cursor_visible(ctx_, visible);
    }
  }

  // --------------------------------------------------------------------
  // Direct cell access (explicit coordinates, bounds-checked, never
  // touches the cursor).
  // --------------------------------------------------------------------

  /** @brief Writes one cell at `(x, y)`.
   * @return `error::out_of_bounds` if `(x, y)` falls outside
   * `[0, columns()) x [0, rows())`; `error::unsupported_operation` if unbound. */
  result<void> put_char(std::size_t x, std::size_t y, char ch, console_color fg, console_color bg) noexcept {
    if (vtbl_ == nullptr) {
      return reloco::unexpected(error::unsupported_operation);
    }
    if (x >= columns() || y >= rows()) {
      return reloco::unexpected(error::out_of_bounds);
    }
    vtbl_->put_cell(ctx_, x, y, ch, fg, bg);
    return {};
  }

  /** @brief Reads the cell at `(x, y)`.
   * @return `error::out_of_bounds` if `(x, y)` falls outside bounds;
   * `error::unsupported_operation` if unbound, or if the backend does
   * not implement the optional `console_traits::get_cell`. */
  [[nodiscard]] result<console_cell> get_char(std::size_t x, std::size_t y) const noexcept {
    if (vtbl_ == nullptr) {
      return reloco::unexpected(error::unsupported_operation);
    }
    if (x >= columns() || y >= rows()) {
      return reloco::unexpected(error::out_of_bounds);
    }
    return vtbl_->get_cell(ctx_, x, y);
  }

  /** @brief Whether the backend shows rich cells itself (`console_traits::put_rich_cell`); `put_rich` works
   * either way, approximating them when it does not. */
  [[nodiscard]] bool supports_rich_cells() const noexcept { return vtbl_ != nullptr && vtbl_->rich; }

  /** @brief Writes one rich cell at `(x, y)`, approximated on a backend without rich cells (see the file docs).
   * @return `error::out_of_bounds` outside the console; `error::unsupported_operation` if unbound. */
  result<void> put_rich(std::size_t x, std::size_t y, const console_rich_cell &cell) noexcept {
    if (vtbl_ == nullptr) {
      return reloco::unexpected(error::unsupported_operation);
    }
    if (x >= columns() || y >= rows()) {
      return reloco::unexpected(error::out_of_bounds);
    }
    vtbl_->put_rich_cell(ctx_, x, y, cell);
    return {};
  }

  /** @brief Reads the rich cell at `(x, y)`: from `get_rich_cell`, or else converted from `get_cell`.
   * @return `error::out_of_bounds` outside the console; `error::unsupported_operation` if unbound or the
   * backend can read back neither. */
  [[nodiscard]] result<console_rich_cell> get_rich(std::size_t x, std::size_t y) const noexcept {
    if (vtbl_ == nullptr) {
      return reloco::unexpected(error::unsupported_operation);
    }
    if (x >= columns() || y >= rows()) {
      return reloco::unexpected(error::out_of_bounds);
    }
    return vtbl_->get_rich_cell(ctx_, x, y);
  }

  /** @brief Fills the `w x h` rectangle at `(x, y)` with @p cell, clipped to the console's bounds. */
  void fill_rich(std::size_t x, std::size_t y, std::size_t w, std::size_t h, const console_rich_cell &cell) noexcept {
    if (vtbl_ == nullptr) {
      return;
    }
    const std::size_t cols = columns();
    const std::size_t r = rows();
    const std::size_t x1 = (x + w > cols) ? cols : x + w;
    const std::size_t y1 = (y + h > r) ? r : y + h;
    for (std::size_t py = y; py < y1; ++py) {
      for (std::size_t px = x; px < x1; ++px) {
        vtbl_->put_rich_cell(ctx_, px, py, cell);
      }
    }
  }

  // --------------------------------------------------------------------
  // Clipped, non-failing multi-cell helpers (never touch the cursor).
  // --------------------------------------------------------------------

  /** @brief Fills the `w x h` rectangle at `(x, y)` with `ch`/`fg`/`bg`,
   * clipped to the console's bounds. */
  void fill_rect(std::size_t x, std::size_t y, std::size_t w, std::size_t h, char ch, console_color fg,
                 console_color bg) noexcept {
    if (vtbl_ == nullptr) {
      return;
    }
    const std::size_t cols = columns();
    const std::size_t r = rows();
    const std::size_t x1 = (x + w > cols) ? cols : x + w;
    const std::size_t y1 = (y + h > r) ? r : y + h;
    if (x >= cols || y >= r || x >= x1 || y >= y1) {
      return;
    }
    for (std::size_t py = y; py < y1; ++py) {
      for (std::size_t px = x; px < x1; ++px) {
        vtbl_->put_cell(ctx_, px, py, ch, fg, bg);
      }
    }
  }

  /** @brief Fills every cell with a space on `bg` (`fg` only matters for
   * any later `write_char`-style text at that cell). Does not move the cursor. */
  void clear(console_color fg, console_color bg) noexcept { fill_rect(0, 0, columns(), rows(), ' ', fg, bg); }

  /**
   * @brief Scrolls the whole console up by `lines` rows: row `i`'s
   * content becomes row `i - lines`'s, and the `lines` newly-exposed
   * rows at the bottom are blanked with `fg`/`bg`. A no-op if unbound,
   * `lines == 0`, or `lines >= rows()` (the latter is equivalent to `clear`).
   * Moving existing content requires the backend's optional
   * `console_traits::get_cell`; without it, `scroll_up` can still blank
   * the bottom `lines` rows but cannot read back and shift what was
   * above them. Both `vga_text_console` and `framebuffer_console`
   * implement `get_cell`.
   */
  void scroll_up(std::size_t lines, console_color fg, console_color bg) noexcept {
    if (vtbl_ == nullptr || lines == 0) {
      return;
    }
    const std::size_t cols = columns();
    const std::size_t r = rows();
    if (lines >= r) {
      clear(fg, bg);
      return;
    }
    for (std::size_t y = 0; y + lines < r; ++y) {
      for (std::size_t x = 0; x < cols; ++x) {
        if (vtbl_->rich) { // keep what an 8-bit cell cannot hold
          auto cell = vtbl_->get_rich_cell(ctx_, x, y + lines);
          if (cell) {
            vtbl_->put_rich_cell(ctx_, x, y, *cell);
          }
        } else if (auto cell = vtbl_->get_cell(ctx_, x, y + lines)) {
          vtbl_->put_cell(ctx_, x, y, cell->ch, cell->fg, cell->bg);
        }
      }
    }
    fill_rect(0, r - lines, cols, lines, ' ', fg, bg);
  }

  // --------------------------------------------------------------------
  // Cursor-driven writing.
  // --------------------------------------------------------------------

  /**
   * @brief Core "insert one glyph" primitive: writes `ch` at the
   * current cursor position using the current colors, then advances
   * the cursor one column, wrapping to the next row (and scrolling if
   * already on the last row) when it runs past the last column. Unlike
   * `put`, this never special-cases `'\n'`/`'\r'`/`'\t'`/`'\b'` -- every
   * `char` is written as a literal glyph. This is the primitive
   * `vt100_terminal` (`vt100.hpp`) builds printable-character insertion
   * on top of.
   */
  void write_char(char ch) noexcept {
    if (vtbl_ == nullptr) {
      return;
    }
    vtbl_->put_cell(ctx_, cursor_x_, cursor_y_, ch, fg_, bg_);
    advance_cursor();
  }

  /**
   * @brief Friendly text convenience: `'\n'` performs a carriage-return
   * + line-feed (column 0, one row down, scrolling if needed), `'\r'`
   * returns to column 0, `'\t'` advances to the next multiple-of-8
   * column (clamped to the last column), `'\b'` moves one column left
   * (clamped to column 0), and every other character is written via
   * `write_char`.
   */
  void put(char ch) noexcept {
    if (vtbl_ == nullptr) {
      return;
    }
    switch (ch) {
    case '\n':
      set_cursor(0, cursor_y_);
      newline();
      break;
    case '\r':
      set_cursor(0, cursor_y_);
      break;
    case '\t': {
      const std::size_t next = (cursor_x_ / 8 + 1) * 8;
      set_cursor(next, cursor_y_);
      break;
    }
    case '\b':
      if (cursor_x_ > 0) {
        set_cursor(cursor_x_ - 1, cursor_y_);
      }
      break;
    default:
      write_char(ch);
      break;
    }
  }

  /** @brief Writes every character of `text` via `put`. */
  void write(string_view text) noexcept {
    for (char c : text) {
      put(c);
    }
  }

  /**
   * @brief Returns a type-erased `reloco::sink` view of this console,
   * writing through `write()` (i.e. with `'\n'`'s friendly CR+LF
   * convenience handling) -- so this `console_ref` can be handed
   * directly to `microfmt::format_to`/similar formatting pipelines
   * (`microfmt::sink` is itself just an alias for `reloco::sink`, same
   * `ctx`/`write_fn` shape, so no further adapting is needed).
   *
   * The returned `sink` stores a pointer back to *this* `console_ref`
   * (not to the bound backend) -- it must not outlive it.
   */
  [[nodiscard]] constexpr sink as_sink() noexcept RELOCO_LIFETIMEBOUND { return sink{this, &sink_write_thunk}; }

private:
  static void sink_write_thunk(void *ctx, string_view sv) noexcept { static_cast<console_ref *>(ctx)->write(sv); }

  void advance_cursor() noexcept {
    const std::size_t cols = columns();
    const std::size_t r = rows();
    if (cols == 0 || r == 0) {
      return;
    }
    std::size_t x = cursor_x_ + 1;
    std::size_t y = cursor_y_;
    if (x >= cols) {
      x = 0;
      ++y;
    }
    if (y >= r) {
      scroll_up(1, fg_, bg_);
      y = r - 1;
    }
    cursor_x_ = x;
    cursor_y_ = y;
    if (vtbl_ != nullptr) {
      vtbl_->move_cursor(ctx_, cursor_x_, cursor_y_);
    }
  }

  void newline() noexcept {
    const std::size_t r = rows();
    if (r == 0) {
      return;
    }
    std::size_t y = cursor_y_ + 1;
    if (y >= r) {
      scroll_up(1, fg_, bg_);
      y = r - 1;
    }
    cursor_y_ = y;
    if (vtbl_ != nullptr) {
      vtbl_->move_cursor(ctx_, cursor_x_, cursor_y_);
    }
  }

  template <typename Backend>
  static void put_cell_entry(void *ctx, std::size_t x, std::size_t y, char ch, console_color fg,
                             console_color bg) noexcept {
    console_traits<Backend>::put_cell(*static_cast<Backend *>(ctx), x, y, ch, fg, bg);
  }

  template <typename Backend>
  static result<console_cell> get_cell_entry(void *ctx, std::size_t x, std::size_t y) noexcept {
    using traits = console_traits<Backend>;
    if constexpr (detail::console_has_get_cell<traits>::value) {
      return traits::get_cell(*static_cast<Backend *>(ctx), x, y);
    } else {
      (void)ctx;
      (void)x;
      (void)y;
      return reloco::unexpected(error::unsupported_operation);
    }
  }

  template <typename Backend>
  static void put_rich_cell_entry(void *ctx, std::size_t x, std::size_t y, const console_rich_cell &cell) noexcept {
    using traits = console_traits<Backend>;
    if constexpr (detail::console_has_put_rich_cell<traits>::value) {
      traits::put_rich_cell(*static_cast<Backend *>(ctx), x, y, cell);
    } else {
      const console_cell c = console_legacy_cell(cell);
      traits::put_cell(*static_cast<Backend *>(ctx), x, y, c.ch, c.fg, c.bg);
    }
  }

  template <typename Backend>
  static result<console_rich_cell> get_rich_cell_entry(void *ctx, std::size_t x, std::size_t y) noexcept {
    using traits = console_traits<Backend>;
    if constexpr (detail::console_has_get_rich_cell<traits>::value) {
      return traits::get_rich_cell(*static_cast<Backend *>(ctx), x, y);
    } else {
      const result<console_cell> c = get_cell_entry<Backend>(ctx, x, y);
      if (!c) {
        return reloco::unexpected(c.error());
      }
      return console_rich_of(*c);
    }
  }

  template <typename Backend> static std::size_t columns_entry(void *ctx) noexcept {
    return console_traits<Backend>::columns(*static_cast<Backend *>(ctx));
  }

  template <typename Backend> static std::size_t rows_entry(void *ctx) noexcept {
    return console_traits<Backend>::rows(*static_cast<Backend *>(ctx));
  }

  template <typename Backend> static void move_cursor_entry(void *ctx, std::size_t x, std::size_t y) noexcept {
    using traits = console_traits<Backend>;
    if constexpr (detail::console_has_move_cursor<traits>::value) {
      traits::move_cursor(*static_cast<Backend *>(ctx), x, y);
    } else {
      (void)ctx;
      (void)x;
      (void)y;
    }
  }

  template <typename Backend> static void set_cursor_visible_entry(void *ctx, bool visible) noexcept {
    using traits = console_traits<Backend>;
    if constexpr (detail::console_has_set_cursor_visible<traits>::value) {
      traits::set_cursor_visible(*static_cast<Backend *>(ctx), visible);
    } else {
      (void)ctx;
      (void)visible;
    }
  }

  template <typename Backend>
  static constexpr vtable s_vtbl{&put_cell_entry<Backend>,
                                 &get_cell_entry<Backend>,
                                 &columns_entry<Backend>,
                                 &rows_entry<Backend>,
                                 &move_cursor_entry<Backend>,
                                 &set_cursor_visible_entry<Backend>,
                                 &put_rich_cell_entry<Backend>,
                                 &get_rich_cell_entry<Backend>,
                                 detail::console_has_put_rich_cell<console_traits<Backend>>::value};

  void *ctx_ = nullptr;
  const vtable *vtbl_ = nullptr;
  std::size_t cursor_x_ = 0;
  std::size_t cursor_y_ = 0;
  console_color fg_ = console_color::light_gray;
  console_color bg_ = console_color::black;
};

} // namespace hw
} // namespace structo
