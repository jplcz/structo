// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file dp_link.hpp
 * @brief Brings up the link to a DisplayPort monitor (DisplayPort 1.1 to 1.4, one stream), and watches over it.
 *
 * Source and monitor must agree on a rate, on a number of lanes, and on how strongly each lane is driven. The source
 * sends patterns, and the monitor tells in its registers what it understands and what it would like to have changed.
 * This is the link training. If it fails, a slower or narrower link is tried.
 *
 * @code
 * struct my_port {                                          // and the two functions that dp_aux needs
 *   void set_link(std::uint8_t rate, std::uint8_t lanes);   // in units of 0.27 Gbit/s: 6, 10, 20 or 30
 *   void set_pattern(structo::display::dp_pattern pattern);
 *   void set_level(std::uint8_t lane, structo::display::dp_level level);
 * };
 *
 * structo::display::dp_link<my_port> link(port, source);
 * RELOCO_RETURN_IF_ERROR(link.connect());
 * RELOCO_ASSIGN_OR_RETURN(const auto got, link.train());
 * if (got.carries(mode.pixel_khz, 24)) { ... }              // otherwise choose a smaller mode
 * @endcode
 *
 * See docs/display.md.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <structo/display/dp_aux.hpp>
#include <structo/display/infoframe.hpp>
#include <structo/display/video_timing.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::display {

/** @brief What the lanes carry. The numbers are those of the register. */
enum class dp_pattern : std::uint8_t {
  none = 0, ///< The picture.
  tps1 = 1, ///< For finding the clock.
  tps2 = 2, ///< For finding the symbols.
  tps3 = 3, ///< The same, for rates from 5.4 Gbit/s on.
  tps4 = 7, ///< The same, for 8.1 Gbit/s. It is scrambled.
};

/** @brief How strongly a lane is driven: each from 0 to 3, and 3 together at most. */
struct dp_level {
  std::uint8_t swing = 0;        ///< 400, 600, 800 and 1200 mV.
  std::uint8_t pre_emphasis = 0; ///< 0, 3.5, 6 and 9.5 dB.

  [[nodiscard]] friend constexpr bool operator==(const dp_level &a, const dp_level &b) noexcept {
    return a.swing == b.swing && a.pre_emphasis == b.pre_emphasis;
  }
  [[nodiscard]] friend constexpr bool operator!=(const dp_level &a, const dp_level &b) noexcept { return !(a == b); }
};

/** @brief What the source can do. */
struct dp_source {
  std::uint8_t max_rate = 30;
  std::uint8_t max_lanes = 4;
  std::uint8_t max_swing = 3;
  std::uint8_t max_pre_emphasis = 3;
  bool tps3 = true;
  bool tps4 = true;
  bool spread = false; ///< The clock is spread by 0.5 % if the monitor allows it, against interference.
};

/** @brief What the monitor can do, from its registers. */
struct dp_capabilities {
  std::uint8_t revision = 0; ///< 0x12 is DisplayPort 1.2.
  std::uint8_t max_rate = 6;
  std::uint8_t max_lanes = 1;
  std::uint8_t interval = 0; ///< How long it looks at a pattern, in 4 ms, or 0 for the usual time.
  bool enhanced_framing = false;
  bool tps3 = false;
  bool tps4 = false;
  bool spread = false;
  bool branch = false; ///< It is no monitor but an adapter or a hub, with a monitor behind it or none.
};

/** @brief A link, and what fits through. */
struct dp_mode {
  std::uint8_t rate = 0; ///< In units of 0.27 Gbit/s: 6, 10, 20 or 30.
  std::uint8_t lanes = 0;
  bool spread = false;

  /** The symbols of a lane in a millisecond. */
  [[nodiscard]] constexpr std::uint32_t symbol_khz() const noexcept { return rate * std::uint32_t{27'000}; }

  /** The bits of the picture in a millisecond. */
  [[nodiscard]] constexpr std::uint32_t room_kbps() const noexcept {
    const std::uint32_t room = symbol_khz() * 8 * lanes;
    return spread ? room - (room >> 8U) - (room >> 9U) : room; // a little more than 0.5 % less
  }

  /** Whether pixels of @p bits come through at @p pixel_khz. */
  [[nodiscard]] constexpr bool carries(std::uint32_t pixel_khz, std::uint8_t bits) const noexcept {
    if (pixel_khz > 4'000'000)
      return false;
    return pixel_khz * bits <= room_kbps();
  }

  /** The fastest clock for pixels of @p bits, for `output_limits::max_pixel_khz`. */
  [[nodiscard]] constexpr std::uint32_t max_pixel_khz(std::uint8_t bits) const noexcept {
    if (bits == 0)
      return 0;
    return static_cast<std::uint32_t>(detail::divide(room_kbps(), bits));
  }
};

/** @brief What a monitor says after a short pulse on the hot-plug wire, or whenever it is asked. */
struct dp_state {
  bool link_good = false;       ///< If not, train again.
  bool monitor_changed = false; ///< Behind an adapter something was plugged in or out: read the EDID again.
  std::uint8_t monitors = 0;    ///< How many are connected. 0 is possible behind an adapter only.
  std::uint8_t reasons = 0;     ///< The bits of register 0x201, such as 0x02 for an automated test. They are cleared.
};

/** @brief The numbers of a stream that the source sends with each picture (the "main stream attributes"). */
struct dp_stream {
  std::uint32_t m = 0; ///< The clock of the pixels is that of the symbols times `m / n`.
  std::uint32_t n = 0;
  std::uint16_t h_total = 0;
  std::uint16_t v_total = 0;
  std::uint16_t h_start = 0; ///< From the start of the sync pulse to the first pixel.
  std::uint16_t v_start = 0;
  std::uint16_t h_sync = 0; ///< Width of the pulse. Bit 15 is set if it is negative.
  std::uint16_t v_sync = 0;
  std::uint16_t width = 0;
  std::uint16_t height = 0;
  std::uint8_t misc0 = 0; ///< What the pixels are.
  std::uint8_t misc1 = 0;
};

namespace detail {

/** @brief `a * 32768 / b`, without a multiplication or a division. @p b is not 0 and, as @p a, less than 2^31. */
[[nodiscard]] constexpr std::uint32_t times_32768_over(std::uint32_t a, std::uint32_t b) noexcept {
  return static_cast<std::uint32_t>(divide(std::uint64_t{a} << 15U, b));
}

/** @brief The bits that tell what the pixels are: misc0, and misc1 in the upper byte. */
[[nodiscard]] constexpr std::uint16_t dp_misc(const picture_format &format, bool high_definition) noexcept {
  const unsigned depth = format.bits_per_color >= 16   ? 4U
                         : format.bits_per_color >= 12 ? 3U
                         : format.bits_per_color >= 10 ? 2U
                         : format.bits_per_color >= 8  ? 1U
                                                       : 0U;
  const unsigned out = depth << 5U;
  if (format.space == color_space::bt2020 || format.encoding == pixel_encoding::ycbcr420)
    return static_cast<std::uint16_t>(out | 1U << 14U); // look into the VSC packet
  if (format.encoding == pixel_encoding::rgb)
    return static_cast<std::uint16_t>(out | (format.range == color_range::limited ? 8U : 0U));
  const bool bt709 = format.space == color_space::bt709 || (format.space == color_space::standard && high_definition);
  return static_cast<std::uint16_t>(out | (format.encoding == pixel_encoding::ycbcr422 ? 2U : 4U) | 8U |
                                    (bt709 ? 16U : 0U));
}

} // namespace detail

/** @brief The numbers of the stream for @p mode on @p link. Nothing for an interlaced mode, or without a link. */
[[nodiscard]] constexpr reloco::optional<dp_stream> stream_for(const video_timing &mode, const dp_mode &link,
                                                               const picture_format &format) noexcept {
  if (mode.interlaced || link.rate == 0 || mode.pixel_khz > 4'000'000)
    return reloco::nullopt;
  dp_stream out;
  out.n = 32'768; // some monitors only work with this one
  out.m = detail::times_32768_over(mode.pixel_khz, link.symbol_khz());
  out.h_total = static_cast<std::uint16_t>(mode.h_total());
  out.v_total = static_cast<std::uint16_t>(mode.v_total());
  out.h_start = static_cast<std::uint16_t>(mode.h_sync + mode.h_back);
  out.v_start = static_cast<std::uint16_t>(mode.v_sync + mode.v_back);
  out.h_sync = static_cast<std::uint16_t>((mode.h_sync & 0x7FFFU) | (mode.h_positive ? 0U : 0x8000U));
  out.v_sync = static_cast<std::uint16_t>((mode.v_sync & 0x7FFFU) | (mode.v_positive ? 0U : 0x8000U));
  out.width = mode.h_active;
  out.height = mode.v_active;
  const std::uint16_t misc = detail::dp_misc(format, is_high_definition(mode));
  out.misc0 = static_cast<std::uint8_t>(misc & 0xFFU);
  out.misc1 = static_cast<std::uint8_t>(misc >> 8U);
  return out;
}

/** @brief The link to a monitor. All functions return when they are done; training needs some milliseconds.
 *
 * @tparam Port Has the functions that are shown at the top of this file and those for `dp_aux`. */
template <typename Port> class RELOCO_POINTER dp_link {
public:
  constexpr dp_link(Port &port RELOCO_LIFETIMEBOUND, const dp_source &source) noexcept : aux_(port), source_(source) {}

  /** Call this when a monitor was plugged in: reads what it can do, and wakes it up. */
  [[nodiscard]] reloco::result<void> connect() noexcept {
    able_ = {};
    now_ = {};
    reloco::array<std::byte, 16> r{};
    const auto ok = aux_.read(dpcd::revision, r.as_span());
    if (!ok)
      return reloco::unexpected(ok.error());
    if ((byte(r, 14) & 0x80U) != 0) {
      // Newer monitors say at the old place only what old sources understand.
      reloco::array<std::byte, 16> newer{};
      const auto more = aux_.read(dpcd::extended_revision, newer.as_span());
      if (more && byte(newer, 0) >= byte(r, 0))
        r = newer;
    }
    if (byte(r, 0) < 0x10)
      return reloco::unexpected(reloco::error::protocol_error);
    able_.revision = static_cast<std::uint8_t>(byte(r, 0));
    able_.max_rate = known_rate(byte(r, 1));
    able_.max_lanes = known_lanes(byte(r, 2) & 0x1FU);
    able_.tps3 = (byte(r, 2) & 0x40U) != 0;
    able_.enhanced_framing = (byte(r, 2) & 0x80U) != 0;
    able_.spread = (byte(r, 3) & 1U) != 0;
    able_.tps4 = (byte(r, 3) & 0x80U) != 0;
    able_.branch = (byte(r, 5) & 1U) != 0;
    const unsigned interval = byte(r, 14) & 0x7FU;
    able_.interval = static_cast<std::uint8_t>(interval > 4 ? 4U : interval);
    return power(true);
  }

  /** What the monitor can do, after `connect()`. */
  [[nodiscard]] constexpr const dp_capabilities &capabilities() const noexcept RELOCO_LIFETIMEBOUND { return able_; }

  /** The fastest link that both sides can do. Whether the cable can, is known after the training. */
  [[nodiscard]] constexpr dp_mode best() const noexcept {
    dp_mode out;
    out.rate = known_rate(source_.max_rate < able_.max_rate ? source_.max_rate : able_.max_rate);
    out.lanes = known_lanes(source_.max_lanes < able_.max_lanes ? source_.max_lanes : able_.max_lanes);
    out.spread = source_.spread && able_.spread;
    return out;
  }

  /** Trains the link, with the fastest that works. */
  [[nodiscard]] reloco::result<dp_mode> train() noexcept { return train(best()); }

  /** Trains the link, with @p most or a slower one. The error is `unsupported_operation` if none works. */
  [[nodiscard]] reloco::result<dp_mode> train(const dp_mode &most) noexcept {
    now_ = {};
    const dp_mode limit = best();
    const std::uint8_t top = known_rate(most.rate < limit.rate ? most.rate : limit.rate);
    dp_mode at = limit;
    at.rate = top;
    at.lanes = known_lanes(most.lanes < limit.lanes ? most.lanes : limit.lanes);
    for (;;) {
      const auto good = attempt(at);
      // Whatever happened, the lanes do not stay with a pattern.
      aux_.port().set_pattern(dp_pattern::none);
      const auto ended = aux_.write_byte(dpcd::training_pattern, 0);
      if (!good)
        return reloco::unexpected(good.error());
      if (!ended)
        return reloco::unexpected(ended.error());
      if (*good) {
        now_ = at;
        return at;
      }
      if (at.rate > 6) {
        at.rate = at.rate > 20 ? std::uint8_t{20} : at.rate > 10 ? std::uint8_t{10} : std::uint8_t{6};
      } else if (at.lanes > 1) {
        at.lanes = static_cast<std::uint8_t>(at.lanes >> 1U);
        at.rate = top;
      } else {
        return reloco::unexpected(reloco::error::unsupported_operation);
      }
    }
  }

  /** The link that was trained last. Its rate is 0 if there is none. */
  [[nodiscard]] constexpr const dp_mode &current() const noexcept RELOCO_LIFETIMEBOUND { return now_; }

  /** Asks the monitor how it is. Call this after a short pulse on the hot-plug wire. */
  [[nodiscard]] reloco::result<dp_state> check() noexcept {
    reloco::array<std::byte, 6> r{};
    const auto ok = aux_.read(dpcd::sink_count, r.as_span());
    if (!ok)
      return reloco::unexpected(ok.error());
    dp_state out;
    out.monitors = static_cast<std::uint8_t>((byte(r, 0) & 0x3FU) | (byte(r, 0) & 0x80U) >> 1U);
    out.reasons = static_cast<std::uint8_t>(byte(r, 1));
    out.monitor_changed = (byte(r, 4) & 0x40U) != 0;
    out.link_good =
        now_.lanes != 0 && (byte(r, 4) & 1U) != 0 && all_lanes(byte(r, 2) | byte(r, 3) << 8U, 7, now_.lanes);
    if (out.reasons != 0) {
      const auto cleared = aux_.write_byte(dpcd::irq_vector, out.reasons);
      if (!cleared)
        return reloco::unexpected(cleared.error());
    }
    return out;
  }

  /** Lets the monitor sleep, or wakes it up. A link must be trained again after that. */
  [[nodiscard]] reloco::result<void> power(bool on) noexcept {
    now_ = {};
    const auto ok = aux_.write_byte(dpcd::power, on ? 1 : 2);
    if (!ok)
      return reloco::unexpected(ok.error());
    if (on)
      aux_.port().wait_us(1000);
    return {};
  }

  /** For the EDID and for other registers. */
  [[nodiscard]] constexpr dp_aux<Port> &aux() noexcept RELOCO_LIFETIMEBOUND { return aux_; }

private:
  static constexpr unsigned clock_tries = 10; ///< In all.
  static constexpr unsigned same_tries = 5;   ///< With the same swing.
  static constexpr unsigned symbol_tries = 6;

  template <std::size_t N>
  [[nodiscard]] static constexpr unsigned byte(const reloco::array<std::byte, N> &r, std::size_t i) noexcept {
    return std::to_integer<unsigned>(r[i]);
  }

  /** The fastest rate that is not above @p rate. */
  [[nodiscard]] static constexpr std::uint8_t known_rate(unsigned rate) noexcept {
    return rate >= 30 ? 30 : rate >= 20 ? 20 : rate >= 10 ? 10 : 6;
  }
  [[nodiscard]] static constexpr std::uint8_t known_lanes(unsigned lanes) noexcept {
    return lanes >= 4 ? 4 : lanes >= 2 ? 2 : 1;
  }

  /** Whether each lane has all bits of @p want, in the four bits that it has in @p status. */
  [[nodiscard]] static constexpr bool all_lanes(unsigned status, unsigned want, std::uint8_t lanes) noexcept {
    for (std::uint8_t i = 0; i < lanes; ++i, status >>= 4U)
      if ((status & want) != want)
        return false;
    return true;
  }

  /** Sends @p pattern with the levels, and tells the monitor of both in one message. */
  [[nodiscard]] reloco::result<void> send(dp_pattern pattern, std::uint8_t lanes) noexcept {
    reloco::array<std::byte, 5> out{};
    const unsigned code = static_cast<unsigned>(pattern);
    out[0] = static_cast<std::byte>(pattern == dp_pattern::tps4 ? code : code | 0x20U); // 0x20: is not scrambled
    for (std::uint8_t i = 0; i < lanes && i < levels_.size(); ++i) {
      const dp_level at = levels_[i];
      const bool most_swing = at.swing >= source_.max_swing;
      const bool most_pre = at.pre_emphasis >= source_.max_pre_emphasis || at.swing + at.pre_emphasis >= 3;
      out[std::size_t{1} + i] = static_cast<std::byte>(
          at.swing | (most_swing ? 4U : 0U) | static_cast<unsigned>(at.pre_emphasis) << 3U | (most_pre ? 0x20U : 0U));
      aux_.port().set_level(i, at);
    }
    aux_.port().set_pattern(pattern);
    return aux_.write(dpcd::training_pattern, out.as_span().first(std::size_t{1} + (lanes < 4 ? lanes : 4U)));
  }

  /** Takes the levels that the monitor asks for. Says whether the swing of a lane has changed. */
  bool adjust(unsigned wishes, std::uint8_t lanes) noexcept {
    bool changed = false;
    for (std::uint8_t i = 0; i < lanes && i < levels_.size(); ++i, wishes >>= 4U) {
      dp_level to;
      const unsigned swing = wishes & 3U;
      const unsigned pre = wishes >> 2U & 3U;
      to.swing = swing < source_.max_swing ? static_cast<std::uint8_t>(swing) : source_.max_swing;
      const unsigned most = to.swing >= 3 ? 0U : 3U - to.swing;
      const unsigned possible = most < source_.max_pre_emphasis ? most : source_.max_pre_emphasis;
      to.pre_emphasis = static_cast<std::uint8_t>(pre < possible ? pre : possible);
      changed = changed || to.swing != levels_[i].swing;
      levels_[i] = to;
    }
    return changed;
  }

  /** Trains exactly @p at. An error is one of the AUX channel. */
  [[nodiscard]] reloco::result<bool> attempt(const dp_mode &at) noexcept {
    levels_ = {};
    aux_.port().set_link(at.rate, at.lanes);
    const reloco::array<std::byte, 2> coding{{at.spread ? std::byte{0x10} : std::byte{0}, std::byte{1}}};
    const auto coded = aux_.write(dpcd::spread, coding.as_span());
    if (!coded)
      return reloco::unexpected(coded.error());
    const reloco::array<std::byte, 2> link{
        {static_cast<std::byte>(at.rate), static_cast<std::byte>(at.lanes | (able_.enhanced_framing ? 0x80U : 0U))}};
    const auto told = aux_.write(dpcd::link_rate, link.as_span());
    if (!told)
      return reloco::unexpected(told.error());

    const auto clock = find_clock(at.lanes);
    if (!clock || !*clock)
      return clock;
    const dp_pattern pattern = at.rate >= 30 && source_.tps4 && able_.tps4 ? dp_pattern::tps4
                               : source_.tps3 && able_.tps3                ? dp_pattern::tps3
                                                                           : dp_pattern::tps2;
    return find_symbols(pattern, at.lanes);
  }

  /** The first half: raises the swing until the monitor has the clock on all lanes. */
  [[nodiscard]] reloco::result<bool> find_clock(std::uint8_t lanes) noexcept {
    unsigned same = 0;
    for (unsigned i = 0; i < clock_tries; ++i) {
      const auto sent = send(dp_pattern::tps1, lanes);
      if (!sent)
        return reloco::unexpected(sent.error());
      wait(able_.revision >= 0x14 ? std::uint8_t{0} : able_.interval, 100);
      reloco::array<std::byte, 6> r{};
      const auto ok = aux_.read(dpcd::lane_status, r.as_span());
      if (!ok)
        return reloco::unexpected(ok.error());
      if (all_lanes(byte(r, 0) | byte(r, 1) << 8U, 1, lanes))
        return true;
      same = adjust(byte(r, 4) | byte(r, 5) << 8U, lanes) ? 0 : same + 1;
      if (same >= same_tries)
        return false;
    }
    return false;
  }

  /** The second half: changes the pre-emphasis until the monitor has the symbols, and the lanes side by side. */
  [[nodiscard]] reloco::result<bool> find_symbols(dp_pattern pattern, std::uint8_t lanes) noexcept {
    for (unsigned i = 0; i < symbol_tries; ++i) {
      const auto sent = send(pattern, lanes);
      if (!sent)
        return reloco::unexpected(sent.error());
      wait(able_.interval, 400);
      reloco::array<std::byte, 6> r{};
      const auto ok = aux_.read(dpcd::lane_status, r.as_span());
      if (!ok)
        return reloco::unexpected(ok.error());
      const unsigned status = byte(r, 0) | byte(r, 1) << 8U;
      if (!all_lanes(status, 1, lanes))
        return false; // has lost the clock
      if (all_lanes(status, 7, lanes) && (byte(r, 2) & 1U) != 0)
        return true;
      static_cast<void>(adjust(byte(r, 4) | byte(r, 5) << 8U, lanes));
    }
    return false;
  }

  /** Waits for as long as the monitor looks at a pattern. */
  void wait(std::uint8_t interval, std::uint32_t usual_us) noexcept {
    aux_.port().wait_us(interval == 0 ? usual_us : interval * std::uint32_t{4000});
  }

  dp_aux<Port> aux_;
  dp_source source_;
  dp_capabilities able_{};
  dp_mode now_{};
  reloco::array<dp_level, 4> levels_{};
};

} // namespace structo::display
