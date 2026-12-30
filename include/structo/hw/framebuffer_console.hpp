// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file framebuffer_console.hpp
 * @brief `structo::hw::framebuffer_console<PixelFormat, Font>`: a
 * `console_ref`-adaptable backend that rasterizes a character-cell text
 * console onto a `framebuffer<PixelFormat>` (`framebuffer.hpp`), one
 * monospace glyph per cell.
 *
 * ## Backing cell storage
 *
 * Pixels are a write-only medium: once a glyph is rasterized, there is
 * no way to read the character back out of the framebuffer itself. To
 * still support `console_ref::get_char` and (more importantly)
 * `console_ref::scroll_up` -- which needs to read a cell's old content
 * to move it -- this backend keeps its own shadow grid of
 * `console_cell`s, exactly mirroring what has been drawn. Per this
 * library's no-hidden-allocation convention, that storage is supplied
 * by the caller as a `reloco::span<console_cell>` of `columns * rows`
 * cells, sized to the framebuffer's dimensions divided by the glyph
 * size (see `try_create`).
 *
 * ## Fonts
 *
 * Glyph rendering is pluggable via the `Font` template parameter, a
 * compile-time trait:
 * @code
 * struct my_font {
 *   static constexpr std::size_t glyph_width = 8;
 *   static constexpr std::size_t glyph_height = 8;
 *   // glyph_height rows, each the glyph's row as a bitmap: bit 7 (MSB) is the leftmost pixel, bit 0 the
 *   // rightmost. Static storage, as Rust's `&'static [u8; H]`.
 *   static const reloco::array<std::uint8_t, glyph_height> &glyph_bitmap(char ch) noexcept;
 * };
 * @endcode
 * A `Font` may also have glyphs past one byte:
 * @code
 *   // The glyph of a Unicode code point, or none if the font lacks it.
 *   static reloco::optional<const reloco::array<std::uint8_t, glyph_height> &> glyph_bitmap_unicode(char32_t cp)
 * noexcept;
 * @endcode
 * The generated fonts in `examples/fonts` have it (Latin, Greek, Cyrillic, box drawing, blocks, arrows, shapes).
 *
 * ## Rich cells
 *
 * The console also takes @ref console_rich_cell "rich cells" (`console_ref::put_rich`): a Unicode character in
 * 256-colour or RGB colours with reverse, underline, strike, bold and dim. Characters the font lacks (or all past
 * one byte, with a byte-only font) are drawn as their ASCII look-alike. Give `try_create` a second span of
 * `columns() * rows()` rich cells to keep them, so that the software cursor and `get_rich` see the full cell;
 * without it the console keeps the 16-colour form.
 *
 * This header ships exactly one built-in `Font`, @ref block_font_8x8,
 * which is an intentionally honest *placeholder*: every non-space,
 * printable character renders as a solid filled block, not a real
 * glyph shape. This is deliberate -- shipping a traced bitmap of an
 * actual existing PC font risks reproducing copyrighted glyph artwork,
 * so this library does not embed one. Bring your own real `Font` (e.g.
 * from an 8x8/8x16 font ROM dump you have the rights to use) for
 * legible text; `block_font_8x8` only proves the rendering pipeline
 * works and is good enough for cursor/cell-geometry testing.
 *
 * ## Software cursor
 *
 * Unlike `vga_text_console` (a real CRTC hardware cursor register this
 * backend has no equivalent of), `framebuffer_console` *emulates* a
 * visible cursor entirely in software: it implements the optional
 * `console_traits::move_cursor`/`set_cursor_visible` customization
 * points (see `console_ref.hpp`'s own docs) by rendering the cursor
 * cell's glyph in reverse video (foreground/background swapped) --
 * exactly what a classic "block cursor" terminal looks like -- rather
 * than drawing a separate overlay shape. Whichever cell currently holds
 * the logical cursor position is kept in reverse video automatically:
 * moving the cursor (`console_ref::set_cursor`) restores the old cell's
 * normal colors and reverses the new one, `set_cursor_visible(false)`
 * restores normal colors without forgetting the position, and writing
 * new content *at* the current cursor cell (`write_char`, `scroll_up`
 * shifting a row through it, ...) keeps rendering it reversed rather
 * than momentarily flashing normal colors.
 *
 * @code
 * std::byte fb_memory[640 * 480 * 4];
 * auto fb = structo::hw::framebuffer<structo::hw::xrgb8888>::try_create(
 *     reloco::span<std::byte>(fb_memory, sizeof(fb_memory)), 640, 480, 640 * 4);
 * structo::hw::console_cell cells[(640 / 8) * (480 / 8)]{};
 * auto console = structo::hw::framebuffer_console<structo::hw::xrgb8888>::try_create(
 *     *fb, reloco::span<structo::hw::console_cell>(cells, sizeof(cells) / sizeof(cells[0])));
 * structo::hw::console_ref ref(*console);
 * ref.write("Hello, framebuffer!\n");
 * @endcode
 */

#include "console_ref.hpp"
#include "framebuffer.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace structo {
namespace hw {

/**
 * @brief Honest placeholder `Font`: every printable, non-space
 * character is a solid filled 8x8 block; space and control characters
 * are blank. See the @file-level docs above for why this is a
 * deliberate stand-in rather than a real bitmap font.
 */
struct block_font_8x8 {
  static constexpr std::size_t glyph_width = 8;
  static constexpr std::size_t glyph_height = 8;

  using glyph = reloco::array<std::uint8_t, glyph_height>;

  [[nodiscard]] static const glyph &glyph_bitmap(char ch) noexcept {
    static constexpr glyph blank{};
    static constexpr glyph block{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const bool printable = ch > ' ' && ch < 0x7F;
    return printable ? block : blank;
  }
};

/**
 * @brief Maps the 16-color @ref console_color palette to RGB, using the
 * conventional CGA/VGA default palette values.
 */
[[nodiscard]] constexpr rgb_color console_color_to_rgb(console_color c) noexcept {
  switch (c) {
  case console_color::black:
    return {0x00, 0x00, 0x00};
  case console_color::blue:
    return {0x00, 0x00, 0xAA};
  case console_color::green:
    return {0x00, 0xAA, 0x00};
  case console_color::cyan:
    return {0x00, 0xAA, 0xAA};
  case console_color::red:
    return {0xAA, 0x00, 0x00};
  case console_color::magenta:
    return {0xAA, 0x00, 0xAA};
  case console_color::brown:
    return {0xAA, 0x55, 0x00};
  case console_color::light_gray:
    return {0xAA, 0xAA, 0xAA};
  case console_color::dark_gray:
    return {0x55, 0x55, 0x55};
  case console_color::light_blue:
    return {0x55, 0x55, 0xFF};
  case console_color::light_green:
    return {0x55, 0xFF, 0x55};
  case console_color::light_cyan:
    return {0x55, 0xFF, 0xFF};
  case console_color::light_red:
    return {0xFF, 0x55, 0x55};
  case console_color::light_magenta:
    return {0xFF, 0x55, 0xFF};
  case console_color::yellow:
    return {0xFF, 0xFF, 0x55};
  case console_color::white:
    return {0xFF, 0xFF, 0xFF};
  }
  return rgb_color::black();
}

namespace detail {

template <typename Font, typename = void> struct font_has_unicode : std::false_type {};
template <typename Font>
struct font_has_unicode<Font, std::void_t<decltype(Font::glyph_bitmap_unicode(char32_t{}))>> : std::true_type {};

/** @brief The RGB of xterm palette entry @p n: the 16 console colours, the 6x6x6 cube, then 24 grays. */
[[nodiscard]] constexpr rgb_color xterm_rgb(std::uint32_t n) noexcept {
  if (n < 16) {
    // The xterm order: black, red, green, yellow, blue, magenta, cyan, white, then their bright forms.
    constexpr reloco::array<console_color, 16> xterm_order{
        {console_color::black, console_color::red, console_color::green, console_color::brown, console_color::blue,
         console_color::magenta, console_color::cyan, console_color::light_gray, console_color::dark_gray,
         console_color::light_red, console_color::light_green, console_color::yellow, console_color::light_blue,
         console_color::light_magenta, console_color::light_cyan, console_color::white}};
    return console_color_to_rgb(xterm_order[n]);
  }
  if (n < 232) {
    constexpr reloco::array<std::uint8_t, 6> level{{0, 95, 135, 175, 215, 255}};
    const std::uint32_t c = n - 16U;
    return {level[c / 36U], level[(c / 6U) % 6U], level[c % 6U]};
  }
  const auto gray = static_cast<std::uint8_t>(8U + 10U * ((n - 232U) % 24U));
  return {gray, gray, gray};
}

/** @brief The RGB of @p c, @p fallback for the default colour. */
[[nodiscard]] constexpr rgb_color rich_rgb(const console_rich_color &c, rgb_color fallback) noexcept {
  switch (c.type) {
  case console_rich_color::kind::indexed:
    return xterm_rgb(c.value & 0xFFU);
  case console_rich_color::kind::rgb:
    return {static_cast<std::uint8_t>((c.value >> 16U) & 0xFFU), static_cast<std::uint8_t>((c.value >> 8U) & 0xFFU),
            static_cast<std::uint8_t>(c.value & 0xFFU)};
  case console_rich_color::kind::default_color:
    return fallback;
  }
  return fallback;
}

} // namespace detail

/**
 * @brief Backend rasterizing a character-cell console onto a
 * `framebuffer<PixelFormat>`, adaptable to @ref console_ref. See the
 * @file-level docs above.
 */
template <typename PixelFormat, typename Font = block_font_8x8> class RELOCO_POINTER framebuffer_console {
public:
  using pixel_format = PixelFormat;
  using font = Font;

  constexpr framebuffer_console() noexcept = default;

  /**
   * @brief Binds a text console to @p fb, dividing its pixel area into
   * `fb.width() / Font::glyph_width` columns by
   * `fb.height() / Font::glyph_height` rows, using @p cell_storage as
   * the backing shadow grid (see the @file-level docs above). Clears
   * every cell to a space on black.
   * @param cell_storage Caller-owned storage, must outlive this
   * console and hold at least `columns() * rows()` cells.
   * @param rich_storage Optional caller-owned storage for rich cells
   * (see the @file-level docs): empty, or at least `columns() * rows()`.
   * @return `error::invalid_argument` if @p fb is too small to fit even
   * one glyph; `error::out_of_range` if @p cell_storage (or a non-empty
   * @p rich_storage) is smaller than `columns() * rows()`.
   */
  [[nodiscard]] static result<framebuffer_console>
  try_create(framebuffer<PixelFormat> fb RELOCO_LIFETIMEBOUND, span<console_cell> cell_storage RELOCO_LIFETIMEBOUND,
             span<console_rich_cell> rich_storage RELOCO_LIFETIMEBOUND = {}) noexcept {
    std::size_t cols = fb.width() / Font::glyph_width;
    std::size_t r = fb.height() / Font::glyph_height;
    if (cols == 0 || r == 0) {
      return reloco::unexpected(error::invalid_argument);
    }
    if (cell_storage.size() < reloco::saturating_product(cols, r) ||
        (!rich_storage.empty() && rich_storage.size() < reloco::saturating_product(cols, r))) {
      return reloco::unexpected(error::out_of_range);
    }
    framebuffer_console console(fb, cols, r, cell_storage, rich_storage);
    console.clear();
    return console;
  }

  [[nodiscard]] constexpr std::size_t columns() const noexcept { return columns_; }
  [[nodiscard]] constexpr std::size_t rows() const noexcept { return rows_; }

  /** @brief The underlying framebuffer being rasterized onto. */
  [[nodiscard]] constexpr const framebuffer<PixelFormat> &pixels() const & noexcept RELOCO_LIFETIMEBOUND { return fb_; }

  [[nodiscard]] constexpr const framebuffer<PixelFormat> &pixels() const && = delete;

  /** @brief Writes `ch`/`fg`/`bg` at `(x, y)`: updates the shadow cell
   * and rasterizes the glyph. UB if out of bounds; callers normally
   * reach this only through a bounds-checked @ref console_ref. If
   * `(x, y)` is the current (visible) cursor cell, rasterizes it in
   * reverse video instead, so writing at the cursor never momentarily
   * "erases" it. */
  void put_cell(std::size_t x, std::size_t y, char ch, console_color fg, console_color bg) noexcept {
    cell_storage_[y * columns_ + x] = {ch, fg, bg};
    if (!rich_storage_.empty()) {
      rich_storage_[y * columns_ + x] = console_rich_of({ch, fg, bg});
    }
    draw_cell(x, y, ch, fg, bg);
  }

  /** @brief Writes a rich cell at `(x, y)` and rasterizes it (see the
   * @file-level docs). UB if out of bounds. */
  void put_rich_cell(std::size_t x, std::size_t y, const console_rich_cell &cell) noexcept {
    cell_storage_[y * columns_ + x] = console_legacy_cell(cell);
    if (!rich_storage_.empty()) {
      rich_storage_[y * columns_ + x] = cell;
    }
    draw_rich(x, y, cell);
  }

  /** @brief Reads the rich cell at `(x, y)`: as written, with rich
   * storage; else the 16-colour cell. UB if out of bounds. */
  [[nodiscard]] console_rich_cell get_rich_cell(std::size_t x, std::size_t y) const noexcept {
    return rich_storage_.empty() ? console_rich_of(cell_storage_[y * columns_ + x]) : rich_storage_[y * columns_ + x];
  }

  /** @brief Reads the shadow cell at `(x, y)`. UB if out of bounds. */
  [[nodiscard]] console_cell get_cell(std::size_t x, std::size_t y) const noexcept {
    return cell_storage_[y * columns_ + x];
  }

  /** @brief Moves the emulated software cursor to `(x, y)`: restores
   * the previous cursor cell's normal colors and, if the cursor is
   * currently visible, rasterizes the new cell in reverse video. UB if
   * out of bounds. */
  void move_cursor(std::size_t x, std::size_t y) noexcept {
    if (x == cursor_x_ && y == cursor_y_) {
      return;
    }
    std::size_t old_x = cursor_x_;
    std::size_t old_y = cursor_y_;
    // Update the cursor position *before* redrawing the old cell, so
    // that redraw -- which checks "is this the cursor cell?" -- sees
    // the old cell as no longer current and renders it in normal
    // colors rather than re-triggering reverse video.
    cursor_x_ = x;
    cursor_y_ = y;
    redraw_cell(old_x, old_y);
    redraw_cell(cursor_x_, cursor_y_);
  }

  /** @brief Shows/hides the emulated software cursor, redrawing the
   * cursor cell either in reverse video (visible) or its normal colors
   * (hidden). */
  void set_cursor_visible(bool visible) noexcept {
    if (visible == cursor_visible_) {
      return;
    }
    cursor_visible_ = visible;
    redraw_cell(cursor_x_, cursor_y_);
  }

private:
  framebuffer_console(framebuffer<PixelFormat> fb RELOCO_LIFETIMEBOUND, std::size_t cols, std::size_t rows,
                      span<console_cell> cell_storage RELOCO_LIFETIMEBOUND,
                      span<console_rich_cell> rich_storage RELOCO_LIFETIMEBOUND) noexcept
      : fb_(fb), columns_(cols), rows_(rows), cell_storage_(cell_storage), rich_storage_(rich_storage) {}

  void clear() noexcept {
    for (std::size_t y = 0; y < rows_; ++y) {
      for (std::size_t x = 0; x < columns_; ++x) {
        put_cell(x, y, ' ', console_color::light_gray, console_color::black);
      }
    }
  }

  /** @brief Rasterizes `(x, y)` using its current shadow cell content,
   * in reverse video if it is the visible cursor cell, normally
   * otherwise. */
  void redraw_cell(std::size_t x, std::size_t y) noexcept {
    if (!rich_storage_.empty()) {
      draw_rich(x, y, rich_storage_[y * columns_ + x]);
      return;
    }
    console_cell cell = cell_storage_[y * columns_ + x];
    draw_cell(x, y, cell.ch, cell.fg, cell.bg);
  }

  using glyph_rows = reloco::array<std::uint8_t, Font::glyph_height>;

  /** @brief The glyph for @p cp: the font's own, else its ASCII look-alike's. */
  [[nodiscard]] static const glyph_rows &glyph_of(char32_t cp) noexcept {
    if constexpr (detail::font_has_unicode<Font>::value) {
      if (const auto g = Font::glyph_bitmap_unicode(cp)) {
        return *g;
      }
    }
    return Font::glyph_bitmap(console_ascii_lookalike(cp));
  }

  /** @brief Rasterizes rich cell @p c at `(x, y)`, reversed if it is
   * the visible cursor cell. */
  void draw_rich(std::size_t x, std::size_t y, const console_rich_cell &c) noexcept {
    console_rich_color fg_color = c.fg;
    if ((c.attrs & console_attr::bold) != 0 && fg_color.type == console_rich_color::kind::indexed &&
        fg_color.value < 8) {
      fg_color.value += 8; // bold brightens the first eight palette colours, as terminals do
    }
    rgb_color fg = detail::rich_rgb(fg_color, console_color_to_rgb(console_color::light_gray));
    rgb_color bg = detail::rich_rgb(c.bg, console_color_to_rgb(console_color::black));
    if ((c.attrs & console_attr::dim) != 0) {
      fg = {static_cast<std::uint8_t>((fg.r + bg.r) / 2), static_cast<std::uint8_t>((fg.g + bg.g) / 2),
            static_cast<std::uint8_t>((fg.b + bg.b) / 2)};
    }
    const bool reversed = (c.attrs & console_attr::reverse) != 0;
    const bool cursor = cursor_visible_ && x == cursor_x_ && y == cursor_y_;
    if (reversed != cursor) {
      const rgb_color t = fg;
      fg = bg;
      bg = t;
    }
    // The right half of a wide character: the font's glyphs are one cell wide, so it stays blank.
    const glyph_rows &bitmap = glyph_of(c.width == 0 ? U' ' : c.ch);
    std::size_t base_x = x * Font::glyph_width;
    std::size_t base_y = y * Font::glyph_height;
    for (std::size_t row = 0; row < Font::glyph_height; ++row) {
      std::uint8_t bits = bitmap[row];
      if (((c.attrs & console_attr::underline) != 0 && row + 1 == Font::glyph_height) ||
          ((c.attrs & console_attr::strike) != 0 && row == Font::glyph_height / 2)) {
        bits = 0xFF;
      }
      for (std::size_t col = 0; col < Font::glyph_width; ++col) {
        bool set = (bits & (0x80u >> col)) != 0;
        auto discard = fb_.put_pixel(base_x + col, base_y + row, set ? fg : bg);
        (void)discard;
      }
    }
  }

  /** @brief Rasterizes `ch`/`fg`/`bg` at `(x, y)`, swapping `fg`/`bg`
   * if `(x, y)` is the current cell and the cursor is visible. */
  void draw_cell(std::size_t x, std::size_t y, char ch, console_color fg, console_color bg) noexcept {
    if (cursor_visible_ && x == cursor_x_ && y == cursor_y_) {
      draw_glyph(x, y, ch, bg, fg);
    } else {
      draw_glyph(x, y, ch, fg, bg);
    }
  }

  void draw_glyph(std::size_t x, std::size_t y, char ch, console_color fg, console_color bg) noexcept {
    const glyph_rows &bitmap = Font::glyph_bitmap(ch);
    rgb_color fg_rgb = console_color_to_rgb(fg);
    rgb_color bg_rgb = console_color_to_rgb(bg);
    std::size_t base_x = x * Font::glyph_width;
    std::size_t base_y = y * Font::glyph_height;
    for (std::size_t row = 0; row < Font::glyph_height; ++row) {
      std::uint8_t bits = bitmap[row];
      for (std::size_t col = 0; col < Font::glyph_width; ++col) {
        bool set = (bits & (0x80u >> col)) != 0;
        auto discard = fb_.put_pixel(base_x + col, base_y + row, set ? fg_rgb : bg_rgb);
        (void)discard;
      }
    }
  }

  framebuffer<PixelFormat> fb_{};
  std::size_t columns_ = 0;
  std::size_t rows_ = 0;
  span<console_cell> cell_storage_{};
  span<console_rich_cell> rich_storage_{};
  std::size_t cursor_x_ = 0;
  std::size_t cursor_y_ = 0;
  bool cursor_visible_ = true;
};

/** @brief Adapts @ref framebuffer_console to @ref console_ref. */
template <typename PixelFormat, typename Font> struct console_traits<framebuffer_console<PixelFormat, Font>> {
  using backend = framebuffer_console<PixelFormat, Font>;

  static void put_cell(backend &b, std::size_t x, std::size_t y, char ch, console_color fg, console_color bg) noexcept {
    b.put_cell(x, y, ch, fg, bg);
  }
  static result<console_cell> get_cell(const backend &b, std::size_t x, std::size_t y) noexcept {
    return b.get_cell(x, y);
  }
  static std::size_t columns(const backend &b) noexcept { return b.columns(); }
  static std::size_t rows(const backend &b) noexcept { return b.rows(); }
  static void move_cursor(backend &b, std::size_t x, std::size_t y) noexcept { b.move_cursor(x, y); }
  static void set_cursor_visible(backend &b, bool visible) noexcept { b.set_cursor_visible(visible); }
  static void put_rich_cell(backend &b, std::size_t x, std::size_t y, const console_rich_cell &c) noexcept {
    b.put_rich_cell(x, y, c);
  }
  static result<console_rich_cell> get_rich_cell(const backend &b, std::size_t x, std::size_t y) noexcept {
    return b.get_rich_cell(x, y);
  }
};

} // namespace hw
} // namespace structo
