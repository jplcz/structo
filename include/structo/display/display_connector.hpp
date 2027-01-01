// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file display_connector.hpp
 * @brief What to do with the hot-plug wire of a display connector, and which mode to show on what was plugged in.
 *
 * @code
 * structo::display::hot_plug hpd(structo::display::hot_plug_times::display_port());
 *
 * // whenever the wire changes, and when hpd.wait_us() is over:
 * if (const auto event = hpd.update(wire_is_high(), now_us())) {
 *   if (*event == structo::display::hot_plug_event::plugged) {
 *     const auto read = [&](std::uint8_t number, reloco::span<std::byte> out) { return aux.read_edid(number, out); };
 *     const auto limit = [&](const structo::display::edid_info &) { return limits; };
 *     const auto choice = structo::display::choose_display(read, limit, block.as_span());
 *     show(choice.mode);                                  // 640x480 if there is no EDID
 *   }
 * }
 * @endcode
 *
 * See docs/display.md.
 */

#include <reloco/expected.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <structo/display/edid.hpp>
#include <structo/display/video_timing.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::display {

/** @brief What the hot-plug wire tells. */
enum class hot_plug_event : std::uint8_t {
  plugged,   ///< There is a monitor: read its EDID, and choose a mode.
  unplugged, ///< It is gone, or its EDID will change. Turn the output off.
  attention, ///< The monitor wants something: see `dp_link::check()`. Only with DisplayPort.
};

/** @brief How long the wire must have a level before it counts, in microseconds. */
struct hot_plug_times {
  std::uint32_t settle = 100'000;    ///< High for so long is a plug that sits. Its pins touch several times before.
  std::uint32_t pulse = 0;           ///< Low for so long and then high again is a wish of the monitor; 0: it has none.
  std::uint32_t unplugged = 100'000; ///< Low for so long is a plug that is out.

  /** DisplayPort: pulses of 0.5 to 1 ms, which a source may measure as 0.25 to 2 ms. */
  [[nodiscard]] static constexpr hot_plug_times display_port() noexcept { return {100'000, 250, 2'000}; }
  /** HDMI: a monitor pulls the wire low for 100 ms or more when its EDID changes. */
  [[nodiscard]] static constexpr hot_plug_times hdmi() noexcept { return {100'000, 0, 90'000}; }
};

/** @brief Makes events of the level of the hot-plug wire. The clock may wrap around. */
class hot_plug {
public:
  constexpr explicit hot_plug(const hot_plug_times &times) noexcept : times_(times) {}

  /** @brief Takes the level of the wire. Call this after each change, and when the time of `wait_us()` is over.
   *
   * @p now_us is a clock in microseconds, whose start does not matter. */
  constexpr reloco::optional<hot_plug_event> update(bool high, std::uint32_t now_us) noexcept {
    const std::uint32_t passed = now_us - since_;
    switch (state_) {
    case state::out:
      if (high)
        enter(state::settling, now_us);
      return reloco::nullopt;
    case state::settling:
      if (!high) {
        enter(state::out, now_us);
        return reloco::nullopt;
      }
      if (passed < times_.settle)
        return reloco::nullopt;
      enter(state::in, now_us);
      return hot_plug_event::plugged;
    case state::in:
      if (!high)
        enter(state::low, now_us);
      return reloco::nullopt;
    case state::low:
      if (passed >= times_.unplugged) {
        enter(high ? state::settling : state::out, now_us);
        return hot_plug_event::unplugged;
      }
      if (!high)
        return reloco::nullopt;
      enter(state::in, now_us);
      if (times_.pulse == 0 || passed < times_.pulse)
        return reloco::nullopt;
      return hot_plug_event::attention;
    }
    return reloco::nullopt;
  }

  /** @brief After what time `update()` must be called even if the wire does not change. Nothing if it need not. */
  [[nodiscard]] constexpr reloco::optional<std::uint32_t> wait_us(std::uint32_t now_us) const noexcept {
    if (state_ != state::settling && state_ != state::low)
      return reloco::nullopt;
    const std::uint32_t whole = state_ == state::settling ? times_.settle : times_.unplugged;
    const std::uint32_t passed = now_us - since_;
    return passed >= whole ? 0U : whole - passed;
  }

  /** @brief Whether a monitor is there, also while it only asks for attention. */
  [[nodiscard]] constexpr bool connected() const noexcept { return state_ == state::in || state_ == state::low; }

private:
  enum class state : std::uint8_t { out, settling, in, low };

  constexpr void enter(state to, std::uint32_t now_us) noexcept {
    state_ = to;
    since_ = now_us;
  }

  hot_plug_times times_;
  std::uint32_t since_ = 0;
  state state_ = state::out;
};

/** @brief The limits of the hardware together with those of a cable and a monitor of HDMI or DVI.
 *
 * @p scrambles says that the source can do HDMI 2.0. Without that, 340 MHz are the most. */
[[nodiscard]] constexpr output_limits hdmi_limits(const output_limits &hardware, const edid_info &monitor,
                                                  bool scrambles = false) noexcept {
  output_limits out = hardware;
  std::uint32_t most = monitor.hdmi.max_tmds_khz != 0 ? monitor.hdmi.max_tmds_khz : 165'000;
  if (most > 340'000 && !(scrambles && monitor.hdmi.scdc))
    most = 340'000;
  if (out.max_pixel_khz > most)
    out.max_pixel_khz = most;
  return out;
}

/** @brief What `choose_display()` has found. */
struct display_choice {
  video_timing mode = safe_mode();
  mode_notes notes{};
  edid_info monitor{};
  bool has_edid = false;  ///< If not, `monitor` is empty.
  bool from_edid = false; ///< If not, no mode of the monitor is possible, and `mode` is 640x480.
};

namespace detail {

/** @brief Reads a block until its sum is right, three times at most. Says whether there are bytes at all. */
template <typename ReadBlock>
[[nodiscard]] bool read_good_block(ReadBlock &read, std::uint8_t number, reloco::span<std::byte> block) noexcept {
  bool any = false;
  for (unsigned i = 0; i < 3; ++i) {
    const auto ok = read(number, block);
    any = ok.has_value();
    if (any && edid_checksum_ok(block))
      return true;
  }
  return any;
}

/** @brief Gives all blocks of an EDID to @p reader. Says whether there is one. */
template <typename Modes, typename ReadBlock>
[[nodiscard]] bool read_blocks(edid_reader<Modes> &reader, ReadBlock &read, reloco::span<std::byte> block,
                               typename edid_reader<Modes>::mode_sink found) noexcept {
  for (std::uint16_t i = 0; i < reader.blocks() && i < 256; ++i) {
    if (!read_good_block(read, static_cast<std::uint8_t>(i), block))
      return i != 0; // what there is has to do
    const auto ok = reader.add(block, found);
    if (!ok && i == 0)
      return false;
  }
  return true;
}

} // namespace detail

/** @brief Reads the EDID of a monitor, and chooses the mode for it. There is always one: 640x480 if all else fails.
 *
 * The EDID is read twice, as its last block may say what modes of the first are possible. So no memory is needed for it
 * but @p block, of 128 bytes.
 *
 * @tparam Modes The tables of standard modes, as for `edid_reader`.
 * @param read `reloco::result<void>(std::uint8_t number, reloco::span<std::byte> block)`, reads a block. It is called
 *   again if the checksum is wrong.
 * @param limits `output_limits(const edid_info &)`, says what is possible with this monitor, such as `hdmi_limits()`.
 */
template <typename Modes = all_modes, typename ReadBlock, typename Limits>
[[nodiscard]] display_choice choose_display(ReadBlock &&read, Limits &&limits, reloco::span<std::byte> block,
                                            const mode_wish &wish = {}) noexcept {
  display_choice out;
  if (block.size() != edid_block_size)
    return out;
  {
    edid_reader<Modes> about; // the same kind as below, so that its code is there once
    auto ignore = [](const video_timing &, const mode_notes &) {};
    if (!detail::read_blocks(about, read, block, ignore))
      return out;
    out.monitor = about.info();
    out.has_edid = true;
  }
  const output_limits possible = limits(static_cast<const edid_info &>(out.monitor));
  mode_picker picker(possible, wish);
  edid_reader<Modes> modes;
  auto offer = [&picker](const video_timing &t, const mode_notes &n) { picker.offer(t, n); };
  static_cast<void>(detail::read_blocks(modes, read, block, offer));
  if (const auto best = picker.best()) {
    out.mode = *best;
    out.notes = picker.notes();
    out.from_edid = true;
  }
  return out;
}

} // namespace structo::display
