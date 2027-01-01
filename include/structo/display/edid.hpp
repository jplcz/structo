// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file edid.hpp
 * @brief What a monitor says of itself: `structo::display::edid_reader` reads an EDID 1.3 or 1.4 with its extensions
 * CTA-861 (HDMI, colours, HDR, sound) and DisplayID, one block of 128 bytes at a time.
 *
 * @code
 * using namespace structo::display;
 * edid_reader<> reader;
 * mode_picker picker(limits);
 * auto offer = [&picker](const video_timing &t, const mode_notes &n) { picker.offer(t, n); };
 * for (unsigned i = 0; i < reader.blocks(); ++i) {       // 1 until the first one has been read
 *   RELOCO_RETURN_IF_ERROR(read_from_monitor(i, block)); // an array<std::byte, 128>
 *   if (!reader.add(block, offer) && i == 0)
 *     return use_a_safe_mode();                          // a bad extension is only left out
 * }
 * const edid_info &monitor = reader.info();
 * @endcode
 *
 * Each mode is given to a function as it is found, so nobody has to keep a list: a `mode_picker` can look at it at
 * once.
 *
 * An EDID comes from outside and is often wrong. Whatever it has, nothing outside of the block is read, parts that make
 * no sense are left out, and the rest is used. What a mode needs of the tables of standard modes is only taken from
 * @p Modes: with `edid_reader<no_modes>` the firmware has no tables, and gets only the modes that are described in
 * full.
 *
 * See docs/display.md.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <structo/display/video_timing.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::display {

/** @brief Bytes of each block of an EDID. */
inline constexpr std::size_t edid_block_size = 128;

/** @brief How the monitor is connected, as an EDID 1.4 says. */
enum class edid_interface : std::uint8_t { unknown, dvi, hdmi_a, hdmi_b, mddi, display_port };

/** @brief A sound format that the monitor can play: a "short audio descriptor" of CTA-861. */
struct edid_audio {
  std::uint8_t format = 0;   ///< 1 is PCM, the others are compressed.
  std::uint8_t channels = 0; ///< At most.
  std::uint8_t rates = 0;    ///< Bit 0: 32 kHz, then 44.1, 48, 88.2, 96, 176.4 and 192.
  std::uint8_t detail = 0;   ///< For PCM, bit 0: 16 bits per sample, then 20 and 24. For others see CTA-861.
};

/** @brief What HDMI adds. */
struct edid_hdmi {
  bool hdmi = false;                  ///< It is HDMI, not DVI: InfoFrames and sound may be sent.
  std::uint16_t physical_address = 0; ///< For CEC: 0x1000 is 1.0.0.0.
  std::uint32_t max_tmds_khz = 0;     ///< Characters per millisecond on the cable; 0 if it does not say, then 165000.
  bool rgb_30 = false;                ///< 10 bits per colour, and so on.
  bool rgb_36 = false;
  bool rgb_48 = false;
  bool deep_ycbcr444 = false; ///< The same also for YCbCr 4:4:4.
  bool ycbcr420_30 = false;
  bool ycbcr420_36 = false;
  bool ycbcr420_48 = false;
  bool scdc = false;                ///< It has the registers of HDMI 2.0 (SCDC).
  bool scrambles_below_340 = false; ///< Scrambling also works at low rates.
  std::uint8_t max_frl = 0;         ///< The fastest "fixed rate link" of HDMI 2.1, 0 if none.
  bool auto_low_latency = false;
  std::uint16_t vrr_min_hz = 0; ///< Variable rate: from,
  std::uint16_t vrr_max_hz = 0; ///< and up to this or, if 0, the rate of the mode.
};

/** @brief HDR: what curves and how bright. The codes of brightness are those of CTA-861; 0 if it does not say. */
struct edid_hdr {
  bool sdr = false;              ///< Traditional gamma with the brightness of SDR,
  bool hdr_gamma = false;        ///< or of HDR.
  bool pq = false;               ///< SMPTE ST 2084, which HDR10 uses.
  bool hlg = false;              ///< Hybrid log-gamma.
  bool static_type1 = false;     ///< Takes the metadata of HDR10.
  std::uint8_t max_code = 0;     ///< 50 * 2^(code / 32) cd/m2.
  std::uint8_t average_code = 0; ///< The same for a whole picture.
  std::uint8_t min_code = 0;     ///< The maximum * (code / 255)^2 / 100.
};

/** @brief Bits of `edid_info::colorimetry`. */
namespace edid_colorimetry {
inline constexpr std::uint16_t xvycc601 = 0x0001;
inline constexpr std::uint16_t xvycc709 = 0x0002;
inline constexpr std::uint16_t sycc601 = 0x0004;
inline constexpr std::uint16_t opycc601 = 0x0008;
inline constexpr std::uint16_t oprgb = 0x0010;
inline constexpr std::uint16_t bt2020_cycc = 0x0020;
inline constexpr std::uint16_t bt2020_ycc = 0x0040;
inline constexpr std::uint16_t bt2020_rgb = 0x0080;
inline constexpr std::uint16_t dci_p3 = 0x8000;
} // namespace edid_colorimetry

/** @brief A text of at most 13 characters in an EDID. */
class edid_text {
public:
  constexpr edid_text() noexcept = default;
  /** @brief The first 13 characters of @p text. */
  constexpr explicit edid_text(reloco::string_view text) noexcept {
    for (std::size_t i = 0; i < text.size(); ++i)
      put(text[i]);
  }
  /** @brief The text. What is not printable ASCII is a `?`. */
  [[nodiscard]] reloco::string_view view() const noexcept RELOCO_LIFETIMEBOUND {
    return reloco::string_view(chars_.as_span().first(size_));
  }
  /** @brief Adds a character, if there is space. */
  constexpr void put(char c) noexcept {
    if (size_ < chars_.size())
      chars_[size_++] = c >= ' ' && c <= '~' ? c : '?';
  }

private:
  reloco::array<char, 13> chars_{};
  std::uint8_t size_ = 0;
};

/** @brief What an EDID says beside the modes. */
struct edid_info {
  std::uint8_t version = 0;
  std::uint8_t revision = 0;
  edid_text manufacturer{}; ///< 3 letters.
  std::uint16_t product = 0;
  std::uint32_t serial = 0;
  edid_text name{};
  edid_text serial_text{};
  std::uint8_t week = 0;  ///< When it was made; 0 if unknown.
  std::uint16_t year = 0; ///< The same, or the model year.

  bool digital = false;
  edid_interface interface = edid_interface::unknown;
  std::uint8_t bits_per_color = 0; ///< 0 if it does not say.
  std::uint8_t width_cm = 0;       ///< 0 if unknown, as for a projector.
  std::uint8_t height_cm = 0;
  std::uint16_t gamma_percent = 0;                ///< 220 is 2.2; 0 if it does not say.
  reloco::array<std::uint16_t, 8> chromaticity{}; ///< x and y of red, green, blue and white, in 1/1024.

  bool continuous = false;    ///< Takes any mode within these ranges:
  std::uint16_t min_v_hz = 0; ///< 0 if it does not say.
  std::uint16_t max_v_hz = 0;
  std::uint16_t min_h_khz = 0;
  std::uint16_t max_h_khz = 0;
  std::uint32_t max_pixel_khz = 0;

  bool ycbcr444 = false;
  bool ycbcr422 = false;
  bool basic_audio = false;             ///< Plays stereo PCM with 32, 44.1 and 48 kHz and 16 bits.
  bool rgb_range_selectable = false;    ///< Follows what the AVI InfoFrame says of the range of RGB,
  bool ycbcr_range_selectable = false;  ///< and of YCbCr.
  std::uint16_t colorimetry = 0;        ///< Bits of `edid_colorimetry`.
  std::uint32_t speakers = 0;           ///< The 24 bits of CTA-861's speaker allocation.
  reloco::array<edid_audio, 8> audio{}; ///< The first `audio_formats`.
  std::uint8_t audio_formats = 0;
  edid_hdmi hdmi{};
  edid_hdr hdr{};
};

/** @brief Whether the sum of the 128 bytes is right. */
[[nodiscard]] constexpr bool edid_checksum_ok(reloco::span<const std::byte> block) noexcept {
  unsigned sum = 0;
  for (std::size_t i = 0; i < block.size(); ++i)
    sum += std::to_integer<unsigned>(block[i]);
  return block.size() == edid_block_size && (sum & 0xFFU) == 0;
}

namespace detail {

/** @brief The modes of the "established timings" from bit 7 of byte 0x23 on, and then those of the descriptor 0xF7, as
 * numbers of DMT. 0 is one that DMT does not have: old modes of IBM and Apple. */
inline constexpr reloco::array<std::uint8_t, 60> established_modes{
    {0,    0,    0x04, 0,    0x05, 0x06, 0x08, 0x09, 0x0a, 0x0b, 0,    0x0f, 0x10, 0x11, 0x12,
     0x24, 0x01, 0x02, 0x03, 0x07, 0x0e, 0x0c, 0x13, 0x15, 0x16, 0x17, 0x18, 0x19, 0x20, 0x21,
     0x23, 0x25, 0x27, 0x2e, 0x2f, 0x30, 0x31, 0x29, 0x2a, 0x2b, 0x2c, 0x39, 0x3a, 0x3b, 0x3c,
     0x33, 0x34, 0x35, 0x36, 0x37, 0x3e, 0x3f, 0x41, 0x42, 0x44, 0x45, 0x46, 0x47, 0x49, 0x4a}};

/** @brief Bytes of a block as numbers. What lies outside is 0. */
class RELOCO_POINTER edid_bytes {
public:
  constexpr explicit edid_bytes(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept : bytes_(bytes) {}

  [[nodiscard]] constexpr std::size_t size() const noexcept { return bytes_.size(); }
  [[nodiscard]] constexpr std::uint8_t operator[](std::size_t i) const noexcept {
    return i < bytes_.size() ? std::to_integer<std::uint8_t>(bytes_[i]) : std::uint8_t{0};
  }
  /** Bytes @p i and the next, the low one first. */
  [[nodiscard]] constexpr std::uint16_t word(std::size_t i) const noexcept {
    return static_cast<std::uint16_t>((*this)[i] | (*this)[i + 1] << 8U);
  }
  /** At most @p count bytes from @p from on. */
  [[nodiscard]] constexpr edid_bytes part(std::size_t from, std::size_t count) const noexcept {
    const std::size_t at = from < bytes_.size() ? from : bytes_.size();
    const std::size_t left = bytes_.size() - at;
    return edid_bytes(bytes_.subspan(at, count < left ? count : left));
  }
  /** All from @p from on. */
  [[nodiscard]] constexpr edid_bytes from(std::size_t from) const noexcept { return part(from, bytes_.size()); }

private:
  reloco::span<const std::byte> bytes_;
};

/** @brief A mode of the 18 bytes of a "detailed timing descriptor". Nothing if it makes no sense. */
[[nodiscard]] constexpr reloco::optional<video_timing> detailed_timing(edid_bytes d) noexcept {
  const auto both = [d](std::size_t low, std::size_t high, unsigned shift) {
    return static_cast<std::uint16_t>(d[low] | (d[high] >> shift & 0xFU) << 8U);
  };
  const unsigned h_blank = both(3, 4, 0);
  const unsigned v_blank = both(6, 7, 0);
  const std::uint8_t more = d[11];
  const std::uint8_t flags = d[17];
  video_timing t;
  t.pixel_khz = d.word(0) * 10U;
  t.h_active = both(2, 4, 4);
  t.v_active = both(5, 7, 4);
  t.h_front = static_cast<std::uint16_t>(d[8] | (more >> 6U & 3U) << 8U);
  t.h_sync = static_cast<std::uint16_t>(d[9] | (more >> 4U & 3U) << 8U);
  t.v_front = static_cast<std::uint16_t>(d[10] >> 4U | (more >> 2U & 3U) << 4U);
  t.v_sync = static_cast<std::uint16_t>((d[10] & 0xFU) | (more & 3U) << 4U);
  const unsigned h_used = unsigned{t.h_front} + t.h_sync;
  const unsigned v_used = unsigned{t.v_front} + t.v_sync;
  if (t.pixel_khz == 0 || t.h_active == 0 || t.v_active == 0 || (h_blank | h_used) == 0 || (v_blank | v_used) == 0)
    return reloco::nullopt;
  // Some monitors have a pause that is too short for its parts. Linux takes the parts then, and so does this.
  t.h_back = static_cast<std::uint16_t>(h_used <= h_blank ? h_blank - h_used : 1U);
  t.v_back = static_cast<std::uint16_t>(v_used <= v_blank ? v_blank - v_used : 1U);
  t.interlaced = (flags & 0x80U) != 0;
  if (t.interlaced)
    t.v_active = static_cast<std::uint16_t>(t.v_active * 2U);
  t.h_positive = (flags & 0x12U) == 0x12U;
  t.v_positive = (flags & 0x1CU) == 0x1CU;
  return t;
}

/** @brief A mode of the 20 bytes of a detailed timing of DisplayID, whose clock has steps of @p khz. */
[[nodiscard]] constexpr reloco::optional<video_timing> display_id_timing(edid_bytes d, std::uint32_t khz) noexcept {
  // All of them are 1 less than what they stand for.
  const std::uint16_t h_blank = d.word(6);
  const std::uint16_t v_blank = d.word(14);
  const auto h_front = static_cast<std::uint16_t>(d.word(8) & 0x7FFFU);
  const auto v_front = static_cast<std::uint16_t>(d.word(16) & 0x7FFFU);
  const std::uint16_t h_sync = d.word(10);
  const std::uint16_t v_sync = d.word(18);
  if (d.size() < 20 || d.word(4) == 0xFFFF || d.word(12) == 0xFFFF || std::uint32_t{h_front} + h_sync >= h_blank ||
      std::uint32_t{v_front} + v_sync >= v_blank)
    return reloco::nullopt;
  video_timing t;
  t.pixel_khz = (std::uint32_t{d.word(0)} + (std::uint32_t{d[2]} << 16U) + 1U) * khz;
  t.h_active = static_cast<std::uint16_t>(d.word(4) + 1U);
  t.v_active = static_cast<std::uint16_t>(d.word(12) + 1U);
  t.h_front = static_cast<std::uint16_t>(h_front + 1U);
  t.h_sync = static_cast<std::uint16_t>(h_sync + 1U);
  t.h_back = static_cast<std::uint16_t>(h_blank - h_front - h_sync - 1);
  t.v_front = static_cast<std::uint16_t>(v_front + 1U);
  t.v_sync = static_cast<std::uint16_t>(v_sync + 1U);
  t.v_back = static_cast<std::uint16_t>(v_blank - v_front - v_sync - 1);
  t.h_positive = (d[9] & 0x80U) != 0;
  t.v_positive = (d[17] & 0x80U) != 0;
  t.interlaced = (d[3] & 0x10U) != 0;
  switch (d[3] & 0xFU) {
  case 2:
    t.aspect = picture_aspect::r4_3;
    break;
  case 4:
    t.aspect = picture_aspect::r16_9;
    break;
  case 6:
    t.aspect = picture_aspect::r64_27;
    break;
  case 7:
    t.aspect = picture_aspect::r256_135;
    break;
  default:
    break;
  }
  return t;
}

} // namespace detail

/** @brief Reads an EDID. See the top of this file. */
template <typename Modes = all_modes> class edid_reader {
public:
  /** @brief Gets each mode, in the order of the EDID. The same mode may come more than once. */
  using mode_sink = reloco::function_ref<void(const video_timing &, const mode_notes &)>;

  /** @brief Reads the next block of 128 bytes, the base block first, and gives its modes to @p found.
   *
   * Errors: `invalid_argument` for another size, `protocol_error` for a wrong checksum or header, and
   * `unsupported_operation` for a major version other than 1 or an extension of another kind. After an error of the
   * base block there is nothing to go on with, but one of an extension only means that it is left out: the next one can
   * be read. */
  [[nodiscard]] reloco::result<void> add(reloco::span<const std::byte> block, mode_sink found) noexcept {
    if (block.size() != edid_block_size)
      return reloco::unexpected(reloco::error::invalid_argument);
    const bool first = read_ == 0;
    if (!first && read_ < UINT16_MAX)
      ++read_;
    if (!edid_checksum_ok(block))
      return reloco::unexpected(reloco::error::protocol_error);
    const detail::edid_bytes b(block);
    if (!first)
      return extension(b, found);
    for (std::size_t i = 0; i < 8; ++i)
      if (b[i] != (i == 0 || i == 7 ? 0x00 : 0xFF))
        return reloco::unexpected(reloco::error::protocol_error);
    if (b[18] != 1)
      return reloco::unexpected(reloco::error::unsupported_operation);
    read_ = 1;
    base(b, found);
    return {};
  }

  /** @brief How many blocks the EDID has with the base block, as far as this is known: 1 at first. */
  [[nodiscard]] constexpr std::uint16_t blocks() const noexcept { return static_cast<std::uint16_t>(extensions_ + 1U); }
  /** @brief What else was found in the blocks so far. */
  [[nodiscard]] constexpr const edid_info &info() const noexcept RELOCO_LIFETIMEBOUND { return info_; }

private:
  /** Gives on a mode, if there is one. */
  static void give(const reloco::optional<video_timing> &t, const mode_notes &notes, mode_sink found) noexcept {
    if (t)
      found(*t, notes);
  }
  /** The mode with its number in CTA-861, if it is one of those. */
  static void give_named(const reloco::optional<video_timing> &t, const mode_notes &notes, mode_sink found) noexcept {
    if (t)
      found(Modes::cta_like(*t).value_or(*t), notes);
  }

  void base(detail::edid_bytes b, mode_sink found) noexcept {
    info_.version = b[18];
    info_.revision = b[19];
    const unsigned letters = unsigned{b[8]} << 8U | b[9];
    for (unsigned shift = 15; shift != 0;) {
      shift -= 5;
      info_.manufacturer.put(static_cast<char>('@' + (letters >> shift & 0x1FU)));
    }
    info_.product = b.word(10);
    info_.serial = b.word(12) | std::uint32_t{b.word(14)} << 16U;
    info_.week = b[16] <= 54 ? b[16] : std::uint8_t{0};
    info_.year = static_cast<std::uint16_t>(1990U + b[17]);

    const std::uint8_t input = b[20];
    const bool v14 = b[19] >= 4;
    info_.digital = (input & 0x80U) != 0;
    if (info_.digital && v14) {
      const unsigned depth = input >> 4U & 7U;
      info_.bits_per_color = static_cast<std::uint8_t>(depth == 0 || depth == 7 ? 0U : 4U + 2U * depth);
      const unsigned how = input & 0xFU;
      info_.interface = how <= 5 ? static_cast<edid_interface>(how) : edid_interface::unknown;
      info_.ycbcr444 = (b[24] & 0x08U) != 0;
      info_.ycbcr422 = (b[24] & 0x10U) != 0;
    }
    if (b[21] != 0 && b[22] != 0) { // otherwise it is an aspect ratio or nothing
      info_.width_cm = b[21];
      info_.height_cm = b[22];
    }
    info_.gamma_percent = b[23] == 0xFF ? std::uint16_t{0} : static_cast<std::uint16_t>(b[23] + 100U);
    info_.continuous = v14 && (b[24] & 1U) != 0;
    for (std::size_t i = 0; i < 8; ++i) {
      const unsigned low = b[25 + i / 4] >> (6U - 2U * (i % 4U)) & 3U;
      info_.chromaticity[i] = static_cast<std::uint16_t>(unsigned{b[27 + i]} << 2U | low);
    }

    for (std::size_t i = 54; i < 126; i += 18) // CVT only if the ranges of an EDID 1.4 say so
      if (v14 && b.word(i) == 0 && b[i + 3] == 0xFD && b[i + 10] == 4)
        formula_ = timing_formula::cvt;
    established(b.part(35, 2), 0, found);
    for (std::size_t i = 38; i < 54; i += 2)
      standard(b[i], b[i + 1], found);
    mode_notes notes;
    notes.preferred = v14 || (b[24] & 2U) != 0;
    notes.native = v14 && (b[24] & 2U) != 0;
    for (std::size_t i = 54; i < 126; i += 18) {
      const detail::edid_bytes d = b.part(i, 18);
      if (d.word(0) == 0)
        descriptor(d, found);
      else
        detailed(d, notes, found);
      notes = {}; // only the first one
    }
    extensions_ = b[126];
  }

  /** The bits of @p bytes stand for modes from the one with the number @p first on. */
  static void established(detail::edid_bytes bytes, std::uint8_t first, mode_sink found) noexcept {
    for (std::uint8_t i = 0; i < 48; ++i) {
      const std::size_t at = std::size_t{first} + i;
      if (at < detail::established_modes.size() && (unsigned{bytes[i / 8U]} << (i % 8U) & 0x80U) != 0)
        give(Modes::dmt(detail::established_modes[at]), {}, found);
    }
  }

  /** A mode of 2 bytes: the width, the aspect ratio and the rate. */
  void standard(std::uint8_t a, std::uint8_t b, mode_sink found) const noexcept {
    if (a == 0 || (a == 1 && b == 1))
      return;
    const auto width = static_cast<std::uint16_t>((a + 31U) * 8U);
    const auto hz = static_cast<std::uint8_t>((b & 0x3FU) + 60U);
    unsigned height = 0;
    switch (b >> 6U) {
    case 0: // was 1:1 before version 1.3
      height = info_.revision >= 3 ? width / 8U * 5U : width;
      break;
    case 1:
      height = width / 4U * 3U;
      break;
    case 2:
      height = width / 8U * 32U / 5U;
      break;
    default:
      height = width / 8U * 9U / 2U;
      break;
    }
    standard_size(width, static_cast<std::uint16_t>(height), hz, found);
  }

  /** The mode of DMT with this size and rate, or the one that a formula gives. */
  void standard_size(std::uint16_t width, std::uint16_t height, std::uint8_t hz, mode_sink found) const noexcept {
    const auto known = Modes::dmt(width, height, hz);
    if (known)
      found(*known, {});
    else if constexpr (Modes::calculates)
      give(calculate_timing(formula_, width, height, hz * 1000U), {}, found);
  }

  static void detailed(detail::edid_bytes d, const mode_notes &notes, mode_sink found) noexcept {
    auto t = detail::detailed_timing(d);
    if (!t)
      return;
    // Its size in millimetres tells modes apart that only have another aspect ratio.
    const unsigned w = d[12] | (d[14] & 0xF0U) << 4U;
    const unsigned h = d[13] | (d[14] & 0xFU) << 8U;
    if (h != 0)
      t->aspect = w * 2U >= h * 3U ? picture_aspect::r16_9 : picture_aspect::r4_3;
    const auto known = Modes::cta_like(*t);
    if (!known)
      t->aspect = picture_aspect::unknown;
    found(known.value_or(*t), notes);
  }

  /** One of the 18-byte parts that is not a mode. */
  void descriptor(detail::edid_bytes d, mode_sink found) noexcept {
    const detail::edid_bytes rest = d.from(5);
    switch (d[3]) {
    case 0xFF:
      text(rest, info_.serial_text);
      break;
    case 0xFC:
      text(rest, info_.name);
      break;
    case 0xFD:
      ranges(d);
      break;
    case 0xFA:
      for (std::size_t i = 0; i < 12; i += 2)
        standard(rest[i], rest[i + 1], found);
      break;
    case 0xF8:
      for (std::size_t i = 1; i < 13; i += 3)
        cvt_code(rest.part(i, 3), found);
      break;
    case 0xF7:
      established(rest.part(1, 6), 16, found);
      break;
    default:
      break;
    }
  }

  static void text(detail::edid_bytes from, edid_text &to) noexcept {
    to = {};
    for (std::size_t i = 0; i < from.size() && from[i] != '\n' && from[i] != 0; ++i)
      to.put(static_cast<char>(from[i]));
  }

  void ranges(detail::edid_bytes d) noexcept {
    const std::uint8_t more = info_.revision >= 4 ? d[4] : std::uint8_t{0}; // 255 to be added
    const auto at = [d, more](std::size_t i, unsigned bits, unsigned set) {
      return static_cast<std::uint16_t>(d[i] + ((more & bits) == set ? 255U : 0U));
    };
    info_.min_v_hz = at(5, 3, 3);
    info_.max_v_hz = static_cast<std::uint16_t>(d[6] + ((more & 2U) != 0 ? 255U : 0U));
    info_.min_h_khz = at(7, 12, 12);
    info_.max_h_khz = static_cast<std::uint16_t>(d[8] + ((more & 8U) != 0 ? 255U : 0U));
    info_.max_pixel_khz = d[9] * 10'000U;
  }

  /** 3 bytes with a size for CVT and the rates. */
  static void cvt_code(detail::edid_bytes c, mode_sink found) noexcept {
    if constexpr (Modes::calculates) {
      if (c[0] == 0)
        return;
      const unsigned height = ((c[0] | (c[1] & 0xF0U) << 4U) + 1U) * 2U;
      unsigned width = 0; // in 8 pixels
      switch (c[1] >> 2U & 3U) {
      case 0:
        width = height / 2U / 3U; // 4:3
        break;
      case 1:
        width = height * 2U / 9U; // 16:9
        break;
      case 2:
        width = height / 5U; // 16:10
        break;
      default:
        width = height * 5U / 24U; // 15:9
        break;
      }
      constexpr reloco::array<std::uint8_t, 5> rates{{60, 85, 75, 60, 50}}; // from bit 0 on; that one is reduced
      const std::size_t best = c[2] >> 5U & 3U;                             // 50, 60, 75, 85
      for (std::size_t i = 0; i < rates.size(); ++i) {
        if ((c[2] >> i & 1U) == 0)
          continue;
        mode_notes notes;
        notes.preferred = i != 0 && 4U - i == best;
        give(calculate_timing(i == 0 ? timing_formula::cvt_reduced : timing_formula::cvt,
                              static_cast<std::uint16_t>(width * 8U), static_cast<std::uint16_t>(height),
                              rates[i] * 1000U),
             notes, found);
      }
    }
  }

  [[nodiscard]] reloco::result<void> extension(detail::edid_bytes b, mode_sink found) noexcept {
    switch (b[0]) {
    case 0x02:
      cta(b, found);
      return {};
    case 0x70:
      display_id(b, found);
      return {};
    case 0xF0: // only says what kinds the next ones are
      return {};
    default:
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
  }

  /** CTA-861: a list of parts of various kinds, and then detailed timings. */
  void cta(detail::edid_bytes b, mode_sink found) noexcept {
    const std::uint8_t revision = b[1];
    const std::size_t timings = b[2];
    if (revision >= 2) {
      info_.basic_audio = info_.basic_audio || (b[3] & 0x40U) != 0;
      info_.ycbcr444 = info_.ycbcr444 || (b[3] & 0x20U) != 0;
      info_.ycbcr422 = info_.ycbcr422 || (b[3] & 0x10U) != 0;
    }
    if (timings < 4 || timings > 127)
      return;
    const detail::edid_bytes parts = revision >= 3 ? b.part(4, timings - 4) : b.part(4, 0);
    // First the map that says which of the modes can also be YCbCr 4:2:0: it may stand behind them.
    detail::edid_bytes map = b.part(0, 0);
    bool all_420 = false;
    for (std::size_t at = 0; at < parts.size();) {
      const std::size_t size = parts[at] & 0x1FU;
      const detail::edid_bytes part = parts.part(at + 1, size);
      if (parts[at] >> 5U == 7 && size >= 1 && part[0] == 15) {
        map = part.from(1);
        all_420 = size == 1;
      }
      at += size + 1U;
    }
    std::size_t mode_number = 0;
    for (std::size_t at = 0; at < parts.size();) {
      const std::size_t size = parts[at] & 0x1FU;
      const detail::edid_bytes part = parts.part(at + 1, size);
      switch (parts[at] >> 5U) {
      case 1:
        audio(part);
        break;
      case 2:
        for (std::size_t i = 0; i < part.size(); ++i, ++mode_number) {
          mode_notes notes;
          notes.ycbcr420 = all_420 || (map[mode_number / 8U] >> (mode_number % 8U) & 1U) != 0;
          cta_mode(part[i], notes, found);
        }
        break;
      case 3:
        vendor(part, found);
        break;
      case 4:
        info_.speakers = part.word(0) | std::uint32_t{part[2]} << 16U;
        break;
      case 7:
        extended(part, found);
        break;
      default:
        break;
      }
      at += size + 1U;
    }
    for (std::size_t at = timings; at + 18 <= edid_block_size - 1 && b.word(at) != 0; at += 18)
      detailed(b.part(at, 18), {}, found);
  }

  /** A byte that is the number of a mode. Of those up to 64, bit 7 says that it is the native one. */
  static void cta_mode(std::uint8_t code, mode_notes notes, mode_sink found) noexcept {
    notes.native = code > 128 && code <= 192;
    give(Modes::cta(notes.native ? static_cast<std::uint8_t>(code & 0x7FU) : code), notes, found);
  }

  void audio(detail::edid_bytes part) noexcept {
    for (std::size_t i = 0; i + 3 <= part.size() && info_.audio_formats < info_.audio.size(); i += 3) {
      edid_audio &a = info_.audio[info_.audio_formats++];
      a.format = part[i] >> 3U & 0xFU;
      a.channels = static_cast<std::uint8_t>((part[i] & 7U) + 1U);
      a.rates = part[i + 1] & 0x7FU;
      a.detail = part[i + 2];
    }
  }

  /** What HDMI defines; the makers of monitors have such parts too. */
  void vendor(detail::edid_bytes p, mode_sink found) noexcept {
    const std::uint32_t who = p.word(0) | std::uint32_t{p[2]} << 16U;
    if (who == 0xC45DD8)
      hdmi_forum(p);
    if (who != 0x000C03 || p.size() < 5)
      return;
    raise_tmds(p[6]);
    edid_hdmi &h = info_.hdmi;
    h.hdmi = true;
    h.physical_address = static_cast<std::uint16_t>(unsigned{p[3]} << 8U | p[4]);
    h.rgb_48 = (p[5] & 0x40U) != 0;
    h.rgb_36 = (p[5] & 0x20U) != 0;
    h.rgb_30 = (p[5] & 0x10U) != 0;
    h.deep_ycbcr444 = (p[5] & 0x08U) != 0;
    if ((p[7] & 0x20U) == 0)
      return;
    const std::size_t at = 8U + ((p[7] & 0x80U) != 0 ? 2U : 0U) + ((p[7] & 0x40U) != 0 ? 2U : 0U);
    const std::size_t count = p[at + 1] >> 5U;
    for (std::size_t i = 0; i < count; ++i) {
      constexpr reloco::array<std::uint8_t, 4> names{{95, 94, 93, 98}}; // the same modes in CTA-861
      const std::size_t number = p[at + 2 + i];
      if (number == 0 || number > names.size())
        continue;
      auto t = Modes::cta(names[number - 1]);
      if (t) {
        t->vic = 0;
        t->hdmi_vic = static_cast<std::uint8_t>(number);
        found(*t, {});
      }
    }
  }

  void raise_tmds(std::uint8_t steps) noexcept {
    const std::uint32_t khz = steps * 5000U;
    info_.hdmi.max_tmds_khz = khz > info_.hdmi.max_tmds_khz ? khz : info_.hdmi.max_tmds_khz;
  }

  /** What HDMI 2.0 and 2.1 add. */
  void hdmi_forum(detail::edid_bytes p) noexcept {
    raise_tmds(p[4]);
    edid_hdmi &h = info_.hdmi;
    h.scdc = (p[5] & 0x80U) != 0;
    h.scrambles_below_340 = (p[5] & 0x08U) != 0;
    h.max_frl = p[6] >> 4U;
    h.ycbcr420_48 = (p[6] & 4U) != 0;
    h.ycbcr420_36 = (p[6] & 2U) != 0;
    h.ycbcr420_30 = (p[6] & 1U) != 0;
    h.auto_low_latency = (p[7] & 2U) != 0;
    h.vrr_min_hz = p[8] & 0x3FU;
    h.vrr_max_hz = static_cast<std::uint16_t>((p[8] & 0xC0U) << 2U | p[9]);
  }

  /** The parts whose kind is in their first byte. */
  void extended(detail::edid_bytes part, mode_sink found) noexcept {
    const detail::edid_bytes p = part.from(1);
    switch (part.size() == 0 ? 0xFF : part[0]) {
    case 0:
      info_.ycbcr_range_selectable = (p[0] & 0x80U) != 0;
      info_.rgb_range_selectable = (p[0] & 0x40U) != 0;
      break;
    case 5:
      info_.colorimetry = p.word(0);
      break;
    case 6:
      info_.hdr.sdr = (p[0] & 1U) != 0;
      info_.hdr.hdr_gamma = (p[0] & 2U) != 0;
      info_.hdr.pq = (p[0] & 4U) != 0;
      info_.hdr.hlg = (p[0] & 8U) != 0;
      info_.hdr.static_type1 = (p[1] & 1U) != 0;
      info_.hdr.max_code = p[2];
      info_.hdr.average_code = p[3];
      info_.hdr.min_code = p[4];
      break;
    case 14: {
      mode_notes notes;
      notes.ycbcr420 = true;
      notes.only_420 = true;
      for (std::size_t i = 0; i < p.size(); ++i)
        cta_mode(p[i], notes, found);
      break;
    }
    case 0x78: // HDMI 2.1: more extensions than old readers are told
      if (p[0] > extensions_)
        extensions_ = p[0];
      break;
    case 0x79: // the same as the HDMI Forum's vendor part, from its 4th byte on
      hdmi_forum(part);
      break;
    default:
      break;
    }
  }

  /** DisplayID: modes that do not fit in the other ways, such as those with more than 655 MHz. */
  static void display_id(detail::edid_bytes b, mode_sink found) noexcept {
    const detail::edid_bytes parts = b.part(5, b[2] <= 121 ? std::size_t{b[2]} : 0);
    for (std::size_t at = 0; at + 3 <= parts.size();) {
      const std::uint8_t kind = parts[at];
      const std::size_t size = parts[at + 2];
      if (kind == 0 && size == 0)
        break;
      const detail::edid_bytes part = parts.part(at + 3, size);
      if (kind == 0x03 || kind == 0x22)
        for (std::size_t i = 0; i + 20 <= part.size(); i += 20) {
          const detail::edid_bytes d = part.part(i, 20);
          mode_notes notes;
          notes.preferred = (d[3] & 0x80U) != 0;
          give_named(detail::display_id_timing(d, kind == 0x03 ? 10U : 1U), notes, found);
        }
      if (kind == 0x07 || kind == 0x08) // a bit for each mode of DMT or CTA-861
        for (std::size_t i = 0; i < part.size() * 8U && i < 127; ++i)
          if ((part[i / 8U] >> (i % 8U) & 1U) != 0) {
            const auto number = static_cast<std::uint8_t>(i + 1U);
            give(kind == 0x07 ? Modes::dmt(number) : Modes::cta(number), {}, found);
          }
      at += size + 3U;
    }
  }

  edid_info info_{};
  timing_formula formula_ = timing_formula::gtf;
  std::uint8_t extensions_ = 0;
  std::uint16_t read_ = 0;
};

} // namespace structo::display
