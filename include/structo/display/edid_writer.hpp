// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file edid_writer.hpp
 * @brief Makes an EDID 1.4 with CTA-861 extensions: for the model of a monitor in a test or a simulator, for a virtual
 * monitor, and for a device that receives video.
 *
 * @code
 * using namespace structo::display;
 * edid_info about;
 * about.name = edid_text("TEST");
 * reloco::array<std::byte, 256> edid{};
 * const reloco::array<video_timing, 1> modes{{*all_modes::cta(16)}};
 * RELOCO_RETURN_IF_ERROR(write_edid_base(edid.as_span().first(128), about, modes, 1));
 * edid_cta_writer cta(edid.as_span().subspan(128));
 * const reloco::array<std::uint8_t, 2> codes{{16, 97}};
 * RELOCO_RETURN_IF_ERROR(cta.modes(codes));
 * RELOCO_RETURN_IF_ERROR(cta.hdmi(about.hdmi));
 * cta.finish(about);
 * @endcode
 *
 * `edid_reader` (`display/edid.hpp`) reads back what this writes.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/display/edid.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::display {

namespace detail {

/** @brief The lowest 8 bits. */
[[nodiscard]] constexpr std::byte low_byte(std::uint32_t v) noexcept { return static_cast<std::byte>(v & 0xFFU); }

/** @brief Puts the last byte so that the sum of all is 0. */
constexpr void write_checksum(reloco::span<std::byte> block) noexcept {
  unsigned sum = 0;
  for (std::size_t i = 0; i + 1 < block.size(); ++i)
    sum += std::to_integer<unsigned>(block[i]);
  if (!block.empty())
    block[block.size() - 1] = low_byte(0U - sum);
}

/** @brief Writes the 18 bytes of a detailed timing. `out_of_range` if a number of @p t does not fit there. */
[[nodiscard]] inline reloco::result<void> write_detailed_timing(reloco::span<std::byte> out, const video_timing &t,
                                                                std::uint16_t width_mm,
                                                                std::uint16_t height_mm) noexcept {
  const std::uint32_t h_blank = t.h_total() - t.h_active;
  const std::uint32_t v_blank = std::uint32_t{t.v_front} + t.v_sync + t.v_back;
  const std::uint32_t lines = t.interlaced ? t.v_active / 2U : t.v_active;
  if (out.size() != 18)
    return reloco::unexpected(reloco::error::invalid_argument);
  const std::uint32_t clock = t.pixel_khz / 10U;
  if (clock == 0 || clock > 0xFFFF || clock * 10U != t.pixel_khz || t.h_active > 4095 || h_blank > 4095 ||
      lines > 4095 || v_blank > 4095 || t.h_front > 1023 || t.h_sync > 1023 || t.v_front > 63 || t.v_sync > 63 ||
      width_mm > 4095 || height_mm > 4095 || (t.interlaced && t.v_active % 2U != 0))
    return reloco::unexpected(reloco::error::out_of_range);
  const auto high = [](std::uint32_t a, std::uint32_t b) { return low_byte((a >> 8U) << 4U | b >> 8U); };
  out[0] = low_byte(clock);
  out[1] = low_byte(clock >> 8U);
  out[2] = low_byte(t.h_active);
  out[3] = low_byte(h_blank);
  out[4] = high(t.h_active, h_blank);
  out[5] = low_byte(lines);
  out[6] = low_byte(v_blank);
  out[7] = high(lines, v_blank);
  out[8] = low_byte(t.h_front);
  out[9] = low_byte(t.h_sync);
  out[10] = low_byte((t.v_front & 0xFU) << 4U | (t.v_sync & 0xFU));
  out[11] = low_byte((std::uint32_t{t.h_front} >> 8U) << 6U | (std::uint32_t{t.h_sync} >> 8U) << 4U |
                     (std::uint32_t{t.v_front} >> 4U) << 2U | unsigned{t.v_sync} >> 4U);
  out[12] = low_byte(width_mm);
  out[13] = low_byte(height_mm);
  out[14] = high(width_mm, height_mm);
  out[15] = std::byte{0};
  out[16] = std::byte{0};
  out[17] = low_byte(0x18U | (t.interlaced ? 0x80U : 0U) | (t.v_positive ? 4U : 0U) | (t.h_positive ? 2U : 0U));
  return {};
}

/** @brief Writes a text descriptor of the given kind. */
constexpr void write_text(reloco::span<std::byte> d, std::uint8_t kind, reloco::string_view text) noexcept {
  d[3] = low_byte(kind);
  for (std::size_t i = 0; i < 13; ++i) // ends with a line feed, and then there are spaces
    d[5 + i] = i < text.size() ? static_cast<std::byte>(text[i]) : i == text.size() ? std::byte{0x0A} : std::byte{0x20};
}

} // namespace detail

/** @brief Writes the base block, 128 bytes.
 *
 * @p modes are described in full, the preferred one first: 1 to 4. A name and the ranges of @p about each take the
 * place of one. @p extensions is how many blocks follow.
 *
 * Errors: `invalid_argument` for a wrong size, no mode, or a manufacturer that is not 3 capital letters;
 * `capacity_exceeded` if there is no space for all; `out_of_range` if a number of a mode or a range does not fit. */
[[nodiscard]] inline reloco::result<void> write_edid_base(reloco::span<std::byte> block, const edid_info &about,
                                                          reloco::span<const video_timing> modes,
                                                          std::uint8_t extensions) noexcept {
  const reloco::string_view maker = about.manufacturer.view();
  if (block.size() != edid_block_size || modes.empty() || maker.size() != 3)
    return reloco::unexpected(reloco::error::invalid_argument);
  unsigned letters = 0;
  for (std::size_t i = 0; i < maker.size(); ++i) {
    if (maker[i] < 'A' || maker[i] > 'Z')
      return reloco::unexpected(reloco::error::invalid_argument);
    letters = letters << 5U | static_cast<unsigned>(maker[i] - '@');
  }
  const bool has_name = !about.name.view().empty();
  const bool has_ranges = about.max_v_hz != 0;
  if (modes.size() > 4U - (has_name ? 1U : 0U) - (has_ranges ? 1U : 0U))
    return reloco::unexpected(reloco::error::capacity_exceeded);
  if (has_ranges && (about.min_v_hz > 255 || about.max_v_hz > 510 || about.min_h_khz > 255 || about.max_h_khz > 510 ||
                     about.max_pixel_khz > 2'550'000))
    return reloco::unexpected(reloco::error::out_of_range);

  const auto put = [&block](std::size_t at, std::uint32_t v) { block[at] = detail::low_byte(v); };
  for (std::size_t i = 0; i < block.size(); ++i)
    put(i, i >= 1 && i <= 6 ? 0xFF : i >= 38 && i < 54 ? 0x01 : 0x00); // the header, and no standard timings
  put(8, letters >> 8U);
  put(9, letters);
  put(10, about.product);
  put(11, about.product >> 8U);
  for (unsigned i = 0; i < 4; ++i)
    put(12 + i, about.serial >> (8U * i));
  put(16, about.week);
  put(17, about.year >= 1990 && about.year <= 2245 ? about.year - 1990U : 0U);
  put(18, 1);
  put(19, 4);
  const unsigned depth = about.bits_per_color >= 6 && about.bits_per_color <= 16 ? about.bits_per_color / 2U - 2U : 0U;
  put(20, 0x80U | depth << 4U | static_cast<unsigned>(about.interface));
  put(21, about.width_cm);
  put(22, about.height_cm);
  put(23, about.gamma_percent >= 100 && about.gamma_percent <= 354 ? about.gamma_percent - 100U : 0xFFU);
  put(24, 2U | (about.continuous ? 1U : 0U) | (about.ycbcr444 ? 8U : 0U) | (about.ycbcr422 ? 16U : 0U));
  for (std::size_t i = 0; i < 8; ++i) {
    put(27 + i, std::uint32_t{about.chromaticity[i]} >> 2U);
    block[25 + i / 4] |= detail::low_byte((about.chromaticity[i] & 3U) << (6U - 2U * (i % 4U)));
  }
  put(35, 0x20); // 640x480 at 60 Hz, which all must have

  std::size_t at = 54;
  for (std::size_t i = 0; i < modes.size(); ++i, at += 18)
    RELOCO_RETURN_IF_ERROR(detail::write_detailed_timing(block.subspan(at, 18), modes[i],
                                                         static_cast<std::uint16_t>(about.width_cm * 10U),
                                                         static_cast<std::uint16_t>(about.height_cm * 10U)));
  if (has_ranges) {
    const auto d = block.subspan(at, 18);
    at += 18;
    const auto less = [](std::uint32_t v) { return detail::low_byte(v > 255 ? v - 255U : v); };
    d[3] = std::byte{0xFD};
    d[4] = detail::low_byte((about.max_v_hz > 255 ? 2U : 0U) | (about.max_h_khz > 255 ? 8U : 0U));
    d[5] = detail::low_byte(about.min_v_hz);
    d[6] = less(about.max_v_hz);
    d[7] = detail::low_byte(about.min_h_khz);
    d[8] = less(about.max_h_khz);
    d[9] = detail::low_byte(static_cast<std::uint32_t>(detail::divide(about.max_pixel_khz + 9'999ULL, 10'000)));
    d[10] = std::byte{1}; // only the ranges, no formula
    for (std::size_t i = 11; i < 18; ++i)
      d[i] = i == 11 ? std::byte{0x0A} : std::byte{0x20};
  }
  if (has_name) {
    detail::write_text(block.subspan(at, 18), 0xFC, about.name.view());
    at += 18;
  }
  for (; at < 126; at += 18)
    block[at + 3] = std::byte{0x10}; // nothing here
  put(126, extensions);
  detail::write_checksum(block);
  return {};
}

/** @brief Writes an extension block of CTA-861. See the top of this file.
 *
 * Call what the monitor has, the detailed timings last, and then `finish()`. Each call gives `capacity_exceeded` and
 * changes nothing if its part does not fit any more, and `invalid_state` if it comes too late. */
class RELOCO_POINTER edid_cta_writer {
public:
  /** @brief @p block is the 128 bytes. With another size nothing fits. */
  explicit edid_cta_writer(reloco::span<std::byte> block RELOCO_LIFETIMEBOUND) noexcept : block_(block) {
    for (std::size_t i = 0; i < block_.size(); ++i)
      block_[i] = std::byte{0};
  }

  /** @brief Modes by their number in CTA-861, at most 31 in a call, the best first. With @p only_420, those that need
   * YCbCr 4:2:0 (at most 30). */
  [[nodiscard]] reloco::result<void> modes(reloco::span<const std::uint8_t> numbers, bool only_420 = false) noexcept {
    const auto at_part = part(only_420 ? 7 : 2, numbers.size() + (only_420 ? 1U : 0U));
    if (!at_part)
      return reloco::unexpected(at_part.error());
    const std::size_t at = *at_part;
    std::size_t to = at;
    if (only_420)
      put(to++, 14);
    for (std::size_t i = 0; i < numbers.size(); ++i)
      put(to + i, numbers[i]);
    return {};
  }
  /** @brief Says that the modes whose bits are set in @p which can also be YCbCr 4:2:0: bit 0 is the first one of
   * `modes()`. */
  [[nodiscard]] reloco::result<void> also_420(std::uint32_t which) noexcept {
    const auto at_part = part(7, 5);
    if (!at_part)
      return reloco::unexpected(at_part.error());
    const std::size_t at = *at_part;
    put(at, 15);
    for (unsigned i = 0; i < 4; ++i)
      put(at + 1 + i, which >> (8U * i));
    return {};
  }
  /** @brief Sound formats. */
  [[nodiscard]] reloco::result<void> audio(reloco::span<const edid_audio> formats, std::uint32_t speakers) noexcept {
    if (formats.size() > 10)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    const std::size_t before = at_;
    const auto at_part = part(1, formats.size() * 3U);
    if (!at_part)
      return reloco::unexpected(at_part.error());
    const std::size_t at = *at_part;
    const auto second = part(4, 3);
    if (!second) {
      at_ = before;
      put(before, 0);
      return reloco::unexpected(second.error());
    }
    for (std::size_t i = 0; i < formats.size(); ++i) {
      const edid_audio &a = formats[i];
      put(at + 3 * i, (a.format & 0xFU) << 3U | ((a.channels - 1U) & 7U));
      put(at + 3 * i + 1, a.rates & 0x7FU);
      put(at + 3 * i + 2, a.detail);
    }
    for (unsigned i = 0; i < 3; ++i)
      put(*second + i, speakers >> (8U * i));
    return {};
  }
  /** @brief What HDMI has: one part, and the one of HDMI 2.0 if anything of that is set. */
  [[nodiscard]] reloco::result<void> hdmi(const edid_hdmi &h) noexcept {
    const bool two = h.scdc || h.max_tmds_khz > 340'000 || h.max_frl != 0 || h.vrr_min_hz != 0 || h.ycbcr420_30 ||
                     h.ycbcr420_36 || h.ycbcr420_48 || h.auto_low_latency;
    const std::uint32_t steps = static_cast<std::uint32_t>(detail::divide(h.max_tmds_khz, 5000));
    if (steps > 255 || h.vrr_min_hz > 63 || h.vrr_max_hz > 1023)
      return reloco::unexpected(reloco::error::out_of_range);
    const std::size_t before = at_;
    const auto a_part = part(3, 7);
    if (!a_part)
      return reloco::unexpected(a_part.error());
    const std::size_t a = *a_part;
    put(a, 0x03);
    put(a + 1, 0x0C);
    put(a + 2, 0x00);
    put(a + 3, std::uint32_t{h.physical_address} >> 8U);
    put(a + 4, h.physical_address);
    put(a + 5,
        (h.rgb_48 ? 0x40U : 0U) | (h.rgb_36 ? 0x20U : 0U) | (h.rgb_30 ? 0x10U : 0U) | (h.deep_ycbcr444 ? 0x08U : 0U));
    put(a + 6, two && steps > 68 ? 68U : steps); // the old part knows no more than 340 MHz
    if (!two)
      return {};
    const auto second = part(3, 10);
    if (!second) {
      for (std::size_t i = before; i < at_; ++i)
        put(i, 0);
      at_ = before;
      return reloco::unexpected(second.error());
    }
    const std::size_t b = *second;
    put(b, 0xD8);
    put(b + 1, 0x5D);
    put(b + 2, 0xC4);
    put(b + 3, 1);
    put(b + 4, steps > 68 ? steps : 0U);
    put(b + 5, (h.scdc ? 0x80U : 0U) | (h.scrambles_below_340 ? 0x08U : 0U));
    put(b + 6,
        (h.max_frl & 0xFU) << 4U | (h.ycbcr420_48 ? 4U : 0U) | (h.ycbcr420_36 ? 2U : 0U) | (h.ycbcr420_30 ? 1U : 0U));
    put(b + 7, h.auto_low_latency ? 2U : 0U);
    put(b + 8, h.vrr_min_hz | (std::uint32_t{h.vrr_max_hz} >> 8U) << 6U);
    put(b + 9, h.vrr_max_hz);
    return {};
  }
  /** @brief HDR. */
  [[nodiscard]] reloco::result<void> hdr(const edid_hdr &h) noexcept {
    const auto at_part = part(7, 6);
    if (!at_part)
      return reloco::unexpected(at_part.error());
    const std::size_t at = *at_part;
    put(at, 6);
    put(at + 1, (h.sdr ? 1U : 0U) | (h.hdr_gamma ? 2U : 0U) | (h.pq ? 4U : 0U) | (h.hlg ? 8U : 0U));
    put(at + 2, h.static_type1 ? 1U : 0U);
    put(at + 3, h.max_code);
    put(at + 4, h.average_code);
    put(at + 5, h.min_code);
    return {};
  }
  /** @brief Which colour spaces (`edid_colorimetry`), and whether it follows the range that the InfoFrame says. */
  [[nodiscard]] reloco::result<void> colors(std::uint16_t colorimetry, bool rgb_range_selectable,
                                            bool ycbcr_range_selectable) noexcept {
    const auto at_part = part(7, 3);
    if (!at_part)
      return reloco::unexpected(at_part.error());
    const std::size_t at = *at_part;
    put(at, 5);
    put(at + 1, colorimetry);
    put(at + 2, std::uint32_t{colorimetry} >> 8U);
    const auto next_part = part(7, 2);
    if (!next_part)
      return reloco::unexpected(next_part.error());
    const std::size_t next = *next_part;
    put(next, 0);
    put(next + 1, 0x0AU | (ycbcr_range_selectable ? 0x80U : 0U) | (rgb_range_selectable ? 0x40U : 0U));
    return {};
  }
  /** @brief A mode in full, such as one that CTA-861 has no number for. Nothing else can follow but such modes. */
  [[nodiscard]] reloco::result<void> timing(const video_timing &t, std::uint16_t width_mm,
                                            std::uint16_t height_mm) noexcept {
    if (block_.size() != edid_block_size || at_ + 18 > edid_block_size - 1)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    RELOCO_RETURN_IF_ERROR(detail::write_detailed_timing(block_.subspan(at_, 18), t, width_mm, height_mm));
    if (timings_ == 0)
      timings_ = at_;
    at_ += 18;
    return {};
  }
  /** @brief Ends the block, with what @p about says of YCbCr and sound. */
  void finish(const edid_info &about) noexcept {
    if (block_.size() != edid_block_size)
      return;
    put(0, 2);
    put(1, 3);
    put(2, static_cast<std::uint32_t>(timings_ != 0 ? timings_ : at_));
    put(3, 0x81U | (about.basic_audio ? 0x40U : 0U) | (about.ycbcr444 ? 0x20U : 0U) | (about.ycbcr422 ? 0x10U : 0U));
    detail::write_checksum(block_);
  }

private:
  void put(std::size_t at, std::uint32_t v) noexcept { block_[at] = detail::low_byte(v); }

  /** Makes a part of @p size bytes, and tells where they are. */
  [[nodiscard]] reloco::result<std::size_t> part(std::uint8_t kind, std::size_t size) noexcept {
    if (timings_ != 0)
      return reloco::unexpected(reloco::error::invalid_state);
    if (block_.size() != edid_block_size || size > 31 || at_ + 1 + size > edid_block_size - 1)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    put(at_, std::uint32_t{kind} << 5U | static_cast<std::uint32_t>(size));
    const std::size_t at = at_ + 1;
    at_ = at + size;
    return at;
  }

  reloco::span<std::byte> block_;
  std::size_t at_ = 4;
  std::size_t timings_ = 0; ///< Where the detailed timings begin; 0: there is none yet.
};

} // namespace structo::display
