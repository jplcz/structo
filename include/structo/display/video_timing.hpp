// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file video_timing.hpp
 * @brief Video modes: the numbers that a display controller needs (`structo::display::video_timing`), the standard
 * modes of CTA-861 and VESA DMT, the formulas GTF and CVT, and `mode_picker`, which finds the best mode that the
 * monitor and the hardware can both do.
 *
 * @code
 * using namespace structo::display;
 * mode_picker picker(output_limits{.max_pixel_khz = 340'000}); // C++20; in C++17 set the members
 * picker.offer(*all_modes::cta(16), {});                       // 1920x1080 at 60 Hz; usually what an EDID offers
 * const video_timing mode = picker.best().value_or(safe_mode());
 * @endcode
 *
 * A line of a picture is its visible pixels, then a pause (the front porch), the sync pulse, and another pause (the
 * back porch). A picture is the same with lines.
 *
 * All of this is integers, needs no memory but what it returns, and is meant for small processors too: those without a
 * division need nothing of the compiler's library for it, and those without a multiplication only the 32-bit one and
 * the 64-bit one (`__mulsi3`, `__muldi3`). Tables and formulas that are not used take no space.
 *
 * See docs/display.md.
 */

#include <reloco/optional.hpp>
#include <structo/display/detail/timing_formula.hpp>
#include <structo/display/detail/video_mode_tables.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::display {

/** @brief The shape of the picture on the screen, as CTA-861 and the AVI InfoFrame know it. */
enum class picture_aspect : std::uint8_t { unknown, r4_3, r16_9, r64_27, r256_135 };

/** @brief A video mode. */
struct video_timing {
  std::uint32_t pixel_khz = 0; ///< Pixels per millisecond.

  std::uint16_t h_active = 0; ///< Visible pixels of a line,
  std::uint16_t h_front = 0;  ///< then those before the sync pulse,
  std::uint16_t h_sync = 0;   ///< of the sync pulse,
  std::uint16_t h_back = 0;   ///< and after it.

  std::uint16_t v_active = 0; ///< Visible lines of a picture; of both fields, if it is interlaced.
  std::uint16_t v_front = 0;  ///< The others are of one field, if it is interlaced.
  std::uint16_t v_sync = 0;
  std::uint16_t v_back = 0;

  bool h_positive = false; ///< The sync pulse is high.
  bool v_positive = false;
  bool interlaced = false; ///< A picture is sent in two halves, the odd and the even lines.
  bool reduced = false;    ///< It has short pauses, for flat panels.

  std::uint8_t vic = 0;      ///< Its number in CTA-861 (for the AVI InfoFrame), or 0.
  std::uint8_t hdmi_vic = 0; ///< Its number in HDMI 1.4 (for the vendor InfoFrame), or 0.
  picture_aspect aspect = picture_aspect::unknown;

  /** @brief Pixels from one line to the next. */
  [[nodiscard]] constexpr std::uint32_t h_total() const noexcept {
    return std::uint32_t{h_active} + h_front + h_sync + h_back;
  }
  /** @brief Lines from one picture to the next. An interlaced one has a line more than its two fields. */
  [[nodiscard]] constexpr std::uint32_t v_total() const noexcept {
    const std::uint32_t pause = std::uint32_t{v_front} + v_sync + v_back;
    return interlaced ? std::uint32_t{v_active} + pause + pause + 1U : std::uint32_t{v_active} + pause;
  }
  /** @brief Pictures in 1000 seconds, or fields of an interlaced mode: 59940 is 59.94 Hz. 0 if it has no size. */
  [[nodiscard]] constexpr std::uint32_t refresh_mhz() const noexcept {
    const std::uint64_t pixels = std::uint64_t{h_total()} * v_total();
    if (pixels == 0)
      return 0;
    const std::uint64_t rate = detail::divide(std::uint64_t{pixel_khz} * 1'000'000U + pixels / 2U, pixels);
    const std::uint64_t fields = interlaced ? rate * 2U : rate;
    return fields > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(fields);
  }
  /** @brief Lines per second. */
  [[nodiscard]] constexpr std::uint32_t line_hz() const noexcept {
    return h_total() == 0 ? 0 : static_cast<std::uint32_t>(detail::divide(std::uint64_t{pixel_khz} * 1000U, h_total()));
  }

  /** @brief Whether both are the same signal; what they are called does not count. */
  [[nodiscard]] constexpr bool same_signal(const video_timing &o) const noexcept {
    return pixel_khz == o.pixel_khz && h_active == o.h_active && h_front == o.h_front && h_sync == o.h_sync &&
           h_back == o.h_back && v_active == o.v_active && v_front == o.v_front && v_sync == o.v_sync &&
           v_back == o.v_back && h_positive == o.h_positive && v_positive == o.v_positive && interlaced == o.interlaced;
  }
};

/** @brief 640x480 at 60 Hz, which every monitor must be able to show. */
[[nodiscard]] constexpr video_timing safe_mode() noexcept {
  video_timing out;
  out.pixel_khz = 25'175;
  out.h_active = 640;
  out.h_front = 16;
  out.h_sync = 96;
  out.h_back = 48;
  out.v_active = 480;
  out.v_front = 10;
  out.v_sync = 2;
  out.v_back = 33;
  out.vic = 1;
  out.aspect = picture_aspect::r4_3;
  return out;
}

namespace detail {

/** @brief How far two numbers are from each other. */
[[nodiscard]] constexpr std::uint32_t distance(std::uint32_t a, std::uint32_t b) noexcept {
  return a > b ? a - b : b - a;
}

/** @brief The parts of a mode from a table. */
[[nodiscard]] constexpr video_timing from_shape(const mode_shape &s, std::uint32_t khz) noexcept {
  video_timing out;
  out.pixel_khz = khz;
  out.h_active = s.h_active;
  out.h_front = s.h_front;
  out.h_sync = s.h_sync;
  out.h_back = s.h_back;
  out.v_active = s.v_active;
  out.v_front = s.v_front;
  out.v_sync = s.v_sync;
  out.v_back = s.v_back;
  out.h_positive = (s.flags & 1U) != 0;
  out.v_positive = (s.flags & 2U) != 0;
  out.interlaced = (s.flags & 4U) != 0;
  out.reduced = (s.flags & 8U) != 0;
  return out;
}

/** @brief Lines of CVT's vertical sync pulse, which tell the aspect ratio. */
[[nodiscard]] constexpr std::uint16_t cvt_sync_lines(std::uint16_t w, std::uint16_t h) noexcept {
  // Whether the width is that of the ratio x:y, rounded down.
  const auto is = [w, h](std::uint16_t x, std::uint16_t y) {
    const std::uint32_t exact = std::uint32_t{h} * x;
    const std::uint32_t have = std::uint32_t{w} * y;
    return exact >= have && exact - have < y;
  };
  return is(4, 3) ? 4 : is(16, 9) ? 5 : is(16, 10) ? 6 : is(5, 4) || is(15, 9) ? 7 : 10;
}

/** @brief Pixels of the horizontal pause by the "duty cycle" of GTF and CVT: 30 % less 0.3 % per microsecond of a line.
 *
 * A line takes @p n / @p q microseconds. The pause is a multiple of 16 pixels. 0 if nothing is left of the 30 %. */
[[nodiscard]] constexpr std::uint32_t pause_of_line(std::uint16_t active, std::uint64_t n, std::uint64_t q,
                                                    bool nearest, bool at_least_20) noexcept {
  if (n > 1'000'000'000 || q > std::uint64_t{1} << 34U) // more than calculate_timing() lets through
    return 0;
  const std::uint64_t whole = 300U * q;
  const std::uint64_t less = 3U * n;
  const std::uint64_t part = whole > less ? whole - less : 0;
  const std::uint64_t rest = 700U * q + less;
  const bool raise = at_least_20 && part < (rest + 3U) / 4U; // to 20 % and 80 %
  const std::uint64_t above = raise ? std::uint64_t{active} : std::uint64_t{active} * part;
  const std::uint64_t below = raise ? 4U : rest;
  return static_cast<std::uint32_t>(divide(above + (nearest ? below * 8U : 0U), below * 16U)) * 16U;
}

} // namespace detail

/** @brief Calculates the mode of @p width x @p height pixels at @p refresh_mhz pictures in 1000 seconds.
 *
 * Nothing if the formula gives none, or for more than 16384 pixels or lines or 500 Hz. CVT rounds
 * the width down to a multiple of 8 pixels, except in its reduced blanking version 2; GTF takes the nearest one. */
[[nodiscard]] constexpr reloco::optional<video_timing>
calculate_timing(timing_formula how, std::uint16_t width, std::uint16_t height, std::uint32_t refresh_mhz) noexcept {
  constexpr std::uint32_t most = 16'384;
  constexpr std::uint32_t second = 1'000'000'000; // in microseconds, times the 1000 of refresh_mhz
  if (width < 8 || height == 0 || width > most || height > most || refresh_mhz < 1000 || refresh_mhz > 500'000)
    return reloco::nullopt;
  const bool gtf = how == timing_formula::gtf;
  const bool second_version = how == timing_formula::cvt_reduced_2 || how == timing_formula::cvt_reduced_2_video;
  const bool reduced = second_version || how == timing_formula::cvt_reduced;

  video_timing out;
  out.h_active = second_version ? width : static_cast<std::uint16_t>((width + (gtf ? 4U : 0U)) & 0xFFF8U);
  out.v_active = height;
  out.reduced = reduced;
  out.h_positive = reduced;
  out.v_positive = !reduced;

  // What is left of a picture's time for the lines, if the vertical pause takes its least. The lines of that pause:
  const std::uint32_t pause_us = reduced ? 460 : 550;
  const std::uint64_t rest = second - std::uint64_t{pause_us} * refresh_mhz;
  const std::uint32_t lines = std::uint32_t{height} + (reduced ? 0U : gtf ? 1U : 3U);
  const std::uint64_t taken = std::uint64_t{pause_us} * refresh_mhz * lines;
  auto pause = static_cast<std::uint32_t>(detail::divide(gtf ? taken + rest / 2U : taken, rest)) + (gtf ? 0U : 1U);

  if (gtf) {
    out.v_front = 1;
    out.v_sync = 3;
    if (pause < 3)
      return reloco::nullopt;
    out.v_back = static_cast<std::uint16_t>(pause - 3U);
  } else if (second_version) {
    out.v_sync = 8;
    out.v_back = 6;
    pause = pause < 15U ? 15U : pause;
    out.v_front = static_cast<std::uint16_t>(pause - 14U);
  } else {
    out.v_front = 3;
    out.v_sync = detail::cvt_sync_lines(out.h_active, height);
    pause = reduced ? pause - (pause < 3U ? pause : 3U) : pause; // version 1 counts the front porch too
    const std::uint32_t least = std::uint32_t{out.v_sync} + 7U;  // 6 until version 1.1 of CVT
    out.v_back = static_cast<std::uint16_t>((pause < least ? least : pause) - out.v_sync);
  }

  if (reduced) {
    out.h_front = second_version ? 8 : 48;
    out.h_sync = 32;
    out.h_back = second_version ? 40 : 80;
    const std::uint64_t pixels = std::uint64_t{out.h_total()} * out.v_total() * refresh_mhz; // in 1'000'000 seconds
    if (how == timing_formula::cvt_reduced)
      out.pixel_khz = 250U * static_cast<std::uint32_t>(detail::divide(pixels, 250'000'000));
    else if (how == timing_formula::cvt_reduced_2)
      out.pixel_khz = static_cast<std::uint32_t>(detail::divide(pixels, 1'000'000));
    else
      out.pixel_khz = static_cast<std::uint32_t>(detail::divide(pixels, 1'001'000));
    return out.pixel_khz == 0 ? reloco::nullopt : reloco::optional<video_timing>(out);
  }

  // A line takes n / q microseconds: in GTF with the lines that were found, in CVT with those that were estimated.
  const std::uint64_t n = gtf ? second : rest;
  const std::uint64_t q = std::uint64_t{refresh_mhz} * (gtf ? out.v_total() : lines);
  const std::uint32_t blank = detail::pause_of_line(out.h_active, n, q, gtf, !gtf);
  const std::uint32_t total = out.h_active + blank;
  // 8 % of the line, in steps of 8 pixels: GTF rounds them, CVT does not.
  const std::uint32_t sync = (gtf ? static_cast<std::uint32_t>(detail::divide(std::uint64_t{total} + 50U, 100))
                                  : static_cast<std::uint32_t>(detail::divide(total, 100))) *
                             8U;
  if (sync == 0 || blank / 2U < sync)
    return reloco::nullopt;
  out.h_front = static_cast<std::uint16_t>(blank / 2U - sync);
  out.h_sync = static_cast<std::uint16_t>(sync);
  out.h_back = static_cast<std::uint16_t>(blank / 2U);
  out.pixel_khz = gtf ? static_cast<std::uint32_t>(detail::divide(total * q * 1000U + n / 2U, n))
                      : 250U * static_cast<std::uint32_t>(detail::divide(total * q * 4U, n));
  return out.pixel_khz == 0 ? reloco::nullopt : reloco::optional<video_timing>(out);
}

/** @brief All standard modes: about 2.9 KiB of tables, if they are used.
 *
 * What needs these modes takes such a type as a template parameter, `tv_modes`, `no_modes` or one of your own saves
 * space. */
struct all_modes {
  static constexpr bool calculates = true; ///< Modes that are in no table may be calculated.

  /** @brief The mode with the number @p vic of CTA-861, 1 to 127 and 193 to 219. */
  [[nodiscard]] static constexpr reloco::optional<video_timing> cta(std::uint8_t vic) noexcept {
    std::size_t at = vic;
    if (at >= 193)
      at -= 65;
    else if (at == 0 || at > 127)
      return reloco::nullopt;
    if (at > detail::cta_codes.size())
      return reloco::nullopt;
    const detail::cta_code code = detail::cta_codes[at - 1];
    const std::size_t shape = code.shape_and_aspect & 0x3FU;
    if (shape >= detail::cta_shapes.size() || code.clock >= detail::cta_clocks.size())
      return reloco::nullopt;
    video_timing out = detail::from_shape(detail::cta_shapes[shape], detail::cta_clocks[code.clock]);
    out.aspect = static_cast<picture_aspect>((code.shape_and_aspect >> 6U) + 1U);
    out.vic = vic;
    return out;
  }
  /** @brief The mode of CTA-861 that is the same signal as @p t, if there is one.
   *
   * Some have the same signal and only another aspect ratio: then it is the one of `t.aspect`, if that is known. */
  [[nodiscard]] static constexpr reloco::optional<video_timing> cta_like(const video_timing &t) noexcept {
    for (std::size_t i = 0; i < detail::cta_codes.size(); ++i) {
      const auto one = cta(static_cast<std::uint8_t>(i < 127 ? i + 1 : i + 66));
      if (one && one->same_signal(t) && (t.aspect == picture_aspect::unknown || t.aspect == one->aspect))
        return one;
    }
    return reloco::nullopt;
  }
  /** @brief The mode with the number @p id of VESA's DMT, 1 to 0x58. */
  [[nodiscard]] static constexpr reloco::optional<video_timing> dmt(std::uint8_t id) noexcept {
    for (std::size_t i = 0; i < detail::dmt_modes.size(); ++i)
      if (detail::dmt_modes[i].id == id)
        return detail::from_shape(detail::dmt_modes[i].shape, detail::dmt_modes[i].pixel_khz);
    for (std::size_t i = 0; i < detail::dmt_formulas.size(); ++i)
      if (detail::dmt_formulas[i].id == id)
        return calculated(detail::dmt_formulas[i]);
    return reloco::nullopt;
  }
  /** @brief The mode of DMT with this size and about @p hz pictures per second, and with long pauses. */
  [[nodiscard]] static constexpr reloco::optional<video_timing> dmt(std::uint16_t width, std::uint16_t height,
                                                                    std::uint8_t hz) noexcept {
    for (std::size_t i = 0; i < detail::dmt_formulas.size(); ++i) {
      const detail::dmt_formula &f = detail::dmt_formulas[i];
      if (f.h_active == width && f.v_active == height && f.hz == hz && f.formula == timing_formula::cvt)
        return calculated(f);
    }
    for (std::size_t i = 0; i < detail::dmt_modes.size(); ++i) {
      const detail::dmt_mode &m = detail::dmt_modes[i];
      if (m.shape.h_active != width || m.shape.v_active != height || (m.shape.flags & 4U) != 0)
        continue;
      const video_timing out = detail::from_shape(m.shape, m.pixel_khz);
      if (detail::distance(out.refresh_mhz(), hz * 1000U) < 500U)
        return out;
    }
    return reloco::nullopt;
  }

private:
  [[nodiscard]] static constexpr reloco::optional<video_timing> calculated(const detail::dmt_formula &f) noexcept {
    return calculate_timing(f.formula, f.h_active, f.v_active, f.hz * 1000U);
  }
};

/** @brief No standard modes, for firmware that has no space for them: only what a monitor describes in full counts. */
struct no_modes {
  static constexpr bool calculates = false;

  [[nodiscard]] static constexpr reloco::optional<video_timing> cta(std::uint8_t /*vic*/) noexcept {
    return reloco::nullopt;
  }
  [[nodiscard]] static constexpr reloco::optional<video_timing> cta_like(const video_timing & /*t*/) noexcept {
    return reloco::nullopt;
  }
  [[nodiscard]] static constexpr reloco::optional<video_timing> dmt(std::uint8_t /*id*/) noexcept {
    return reloco::nullopt;
  }
  [[nodiscard]] static constexpr reloco::optional<video_timing> dmt(std::uint16_t /*w*/, std::uint16_t /*h*/,
                                                                    std::uint8_t /*hz*/) noexcept {
    return reloco::nullopt;
  }
};

/** @brief Only the modes of CTA-861, in 1.7 KiB: what HDMI needs, and nearly every monitor has modes of them. */
struct tv_modes : no_modes {
  [[nodiscard]] static constexpr reloco::optional<video_timing> cta(std::uint8_t vic) noexcept {
    return all_modes::cta(vic);
  }
  [[nodiscard]] static constexpr reloco::optional<video_timing> cta_like(const video_timing &t) noexcept {
    return all_modes::cta_like(t);
  }
};

/** @brief What the display controller, the cable and the memory can do. */
struct output_limits {
  std::uint32_t min_pixel_khz = 0;
  std::uint32_t max_pixel_khz = UINT32_MAX; ///< The least of all: the PLL, the link, and what the memory can deliver.
  std::uint16_t max_h_active = UINT16_MAX;
  std::uint16_t max_v_active = UINT16_MAX;
  std::uint16_t max_field = UINT16_MAX; ///< The largest number that fits in a register for a part of a line or picture.
  std::uint16_t h_step = 1;             ///< Each part of a line must be a multiple of this, a power of two.
  std::uint16_t min_h_blank = 0;        ///< Pixels that the hardware needs between two lines.
  std::uint16_t min_v_blank = 0;        ///< Lines that it needs between two pictures.
  bool interlaced = false;

  /** @brief Whether @p t can be shown. */
  [[nodiscard]] constexpr bool allow(const video_timing &t) const noexcept {
    const auto fits = [this](std::uint16_t a, std::uint16_t b, std::uint16_t c, std::uint16_t d) {
      return a <= max_field && b <= max_field && c <= max_field && d <= max_field;
    };
    return t.pixel_khz != 0 && t.h_active != 0 && t.v_active != 0 && t.h_sync != 0 && t.v_sync != 0 &&
           t.pixel_khz >= min_pixel_khz && t.pixel_khz <= max_pixel_khz && t.h_active <= max_h_active &&
           t.v_active <= max_v_active && (interlaced || !t.interlaced) &&
           fits(t.h_active, t.h_front, t.h_sync, t.h_back) && fits(t.v_active, t.v_front, t.v_sync, t.v_back) &&
           ((t.h_active | t.h_front | t.h_sync | t.h_back) & (h_step - 1)) == 0 &&
           t.h_total() - t.h_active >= min_h_blank && t.v_total() - t.v_active >= min_v_blank;
  }
};

/** @brief What is known of a mode beside its numbers. */
struct mode_notes {
  bool preferred = false; ///< The monitor likes it best.
  bool native = false;    ///< It has exactly the pixels of the panel.
  bool ycbcr420 = false;  ///< The monitor can also show it as YCbCr 4:2:0,
  bool only_420 = false;  ///< or only so.
};

/** @brief What the user wants. 0 is anything. */
struct mode_wish {
  std::uint16_t width = 0;
  std::uint16_t height = 0;
  std::uint32_t refresh_mhz = 0;
};

/** @brief Keeps the best of the modes that it is offered, so nobody needs a list of them.
 *
 * Without a wish the best one is what the monitor prefers, then its native size, then the largest and the fastest. With
 * one, it is the size that was asked for and then the nearest rate; if the monitor has no such size, it is as without.
 */
class mode_picker {
public:
  constexpr mode_picker() noexcept = default;
  constexpr explicit mode_picker(const output_limits &limits, const mode_wish &wish = {}, bool can_420 = false) noexcept
      : limits_(limits), wish_(wish), can_420_(can_420) {}

  /** @brief Looks at a mode. */
  constexpr void offer(const video_timing &t, const mode_notes &notes) noexcept {
    if (!limits_.allow(t) || (notes.only_420 && !can_420_))
      return;
    const rank now = rank_of(t, notes);
    if (best_ && !now.above(rank_))
      return;
    best_ = t;
    notes_ = notes;
    rank_ = now;
  }
  /** @brief The best so far, if there was one that the hardware can show. */
  [[nodiscard]] constexpr reloco::optional<video_timing> best() const noexcept { return best_; }
  /** @brief What was said of it. */
  [[nodiscard]] constexpr mode_notes notes() const noexcept { return notes_; }

private:
  /** What is compared, the first first. */
  struct rank {
    std::uint8_t kind = 0;
    std::uint32_t area = 0;
    std::uint32_t rate = 0;

    [[nodiscard]] constexpr bool above(const rank &o) const noexcept {
      return kind != o.kind ? kind > o.kind : area != o.area ? area > o.area : rate > o.rate;
    }
  };

  [[nodiscard]] constexpr rank rank_of(const video_timing &t, const mode_notes &notes) const noexcept {
    rank out;
    const bool wished = wish_.width != 0 && t.h_active == wish_.width && t.v_active == wish_.height;
    out.kind = static_cast<std::uint8_t>((wished ? 8U : 0U) | (notes.preferred && !wished ? 4U : 0U) |
                                         (notes.native && !wished ? 2U : 0U) | (t.interlaced ? 0U : 1U));
    out.area = std::uint32_t{t.h_active} * t.v_active;
    out.rate = t.refresh_mhz();
    if (wish_.refresh_mhz != 0 && (wished || wish_.width == 0)) { // The nearer, the higher.
      out.rate = UINT32_MAX - detail::distance(out.rate, wish_.refresh_mhz);
    }
    return out;
  }

  output_limits limits_{};
  mode_wish wish_{};
  bool can_420_ = false;
  mode_notes notes_{};
  rank rank_{};
  reloco::optional<video_timing> best_{};
};

} // namespace structo::display
