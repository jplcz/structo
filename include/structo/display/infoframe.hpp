// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file infoframe.hpp
 * @brief What a source tells a monitor about the picture and the sound that it sends: the InfoFrames of HDMI, and the
 * packets that DisplayPort has for the same.
 *
 * @code
 * using namespace structo::display;
 * const picture_format format = best_format(mode, monitor);            // RGB, and the range that the monitor expects
 * const hdmi_packet avi = avi_infoframe(mode, format, monitor);        // 3 + 28 bytes, for each picture
 * const hdmi_packet name = spd_infoframe("ACME", "GPU", spd_source::pc);
 *
 * const dp_packet colors = vsc_packet(format);                         // DisplayPort: 4 + 32 bytes
 * @endcode
 *
 * The error correction that follows each part of a packet on the cable is left to the hardware.
 *
 * See docs/display.md.
 */

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <structo/display/edid.hpp>
#include <structo/display/video_timing.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::display {

/** @brief How a pixel is sent. */
enum class pixel_encoding : std::uint8_t { rgb, ycbcr444, ycbcr422, ycbcr420 };

/** @brief Which colours the numbers of a pixel mean. */
enum class color_space : std::uint8_t {
  standard, ///< What is usual: sRGB, or for YCbCr what the size of the picture tells.
  bt601,    ///< YCbCr of old television.
  bt709,    ///< YCbCr of HD television.
  bt2020,   ///< RGB or YCbCr with the wide colours of UHD and HDR.
};

/** @brief Which numbers are black and white. */
enum class color_range : std::uint8_t {
  limited, ///< 16 to 235 with 8 bits, as in television.
  full,    ///< 0 to 255.
};

/** @brief How the pixels are sent. */
struct picture_format {
  pixel_encoding encoding = pixel_encoding::rgb;
  color_space space = color_space::standard;
  color_range range = color_range::full;
  std::uint8_t bits_per_color = 8;
};

/** @brief A packet of HDMI: 3 bytes of header, and the body, whose first byte is the checksum of an InfoFrame. */
struct hdmi_packet {
  reloco::array<std::byte, 3> header{};
  reloco::array<std::byte, 28> body{};
};

/** @brief A packet of DisplayPort ("secondary data packet"). */
struct dp_packet {
  reloco::array<std::byte, 4> header{};
  reloco::array<std::byte, 32> data{};
};

/** @brief What kind of device sends. */
enum class spd_source : std::uint8_t { unknown = 0, set_top_box = 1, camera = 5, game = 8, pc = 9 };

/** @brief Whether the picture has the matrix of HD television, if nothing else is said. */
[[nodiscard]] constexpr bool is_high_definition(const video_timing &mode) noexcept { return mode.v_active >= 720; }

/** @brief The range of RGB that a monitor expects if nobody tells it: that of television for the modes of CTA-861, but
 * not for 640x480. */
[[nodiscard]] constexpr color_range default_rgb_range(const video_timing &mode) noexcept {
  return mode.vic > 1 || mode.hdmi_vic != 0 ? color_range::limited : color_range::full;
}

/** @brief RGB with 8 bits, in a range that @p monitor understands: the full one, if it can be told so or has it anyway.
 *
 * With @p ycbcr420 it is YCbCr 4:2:0, for a mode that is only possible so. For DisplayPort the full range is always
 * right. */
[[nodiscard]] constexpr picture_format best_format(const video_timing &mode, const edid_info &monitor,
                                                   bool ycbcr420 = false) noexcept {
  picture_format out;
  if (ycbcr420) {
    out.encoding = pixel_encoding::ycbcr420;
    out.range = color_range::limited;
    return out;
  }
  const bool dvi = !monitor.hdmi.hdmi; // those know no other range
  out.range = dvi || monitor.rgb_range_selectable ? color_range::full : default_rgb_range(mode);
  return out;
}

namespace detail {

/** @brief Fills the packet of an InfoFrame. */
class infoframe_writer {
public:
  constexpr infoframe_writer(std::uint8_t type, std::uint8_t version, std::uint8_t length) noexcept : length_(length) {
    packet_.header[0] = static_cast<std::byte>(0x80U | type);
    packet_.header[1] = static_cast<std::byte>(version);
    packet_.header[2] = static_cast<std::byte>(length);
  }
  /** Sets byte @p at of those that the standard calls "data byte", from 1 on. */
  constexpr void put(std::size_t at, std::uint32_t v) noexcept { packet_.body[at] = static_cast<std::byte>(v & 0xFFU); }
  /** Two bytes, the low one first. */
  constexpr void put_word(std::size_t at, std::uint32_t v) noexcept {
    put(at, v);
    put(at + 1, v >> 8U);
  }
  constexpr void version(std::uint8_t v) noexcept { packet_.header[1] = static_cast<std::byte>(v); }
  /** The packet with its checksum. */
  [[nodiscard]] constexpr hdmi_packet finish() const noexcept {
    hdmi_packet out = packet_;
    unsigned sum = 0;
    for (std::size_t i = 0; i < out.header.size(); ++i)
      sum += std::to_integer<unsigned>(out.header[i]);
    for (std::size_t i = 1; i <= length_ && i < out.body.size(); ++i)
      sum += std::to_integer<unsigned>(out.body[i]);
    out.body[0] = static_cast<std::byte>((0U - sum) & 0xFFU);
    return out;
  }

private:
  hdmi_packet packet_{};
  std::uint8_t length_;
};

/** @brief Whether the pixels of an interlaced mode are sent twice, as the clock of a cable has a minimum. */
[[nodiscard]] constexpr bool pixels_are_doubled(std::uint8_t vic) noexcept {
  return (vic >= 6 && vic <= 9) || (vic >= 21 && vic <= 24) || vic == 44 || vic == 45 || vic == 50 || vic == 51 ||
         vic == 54 || vic == 55 || vic == 58 || vic == 59;
}

/** @brief Whether the mode is announced by its number of HDMI 1.4, and not by that of CTA-861.
 *
 * These five modes are older than their numbers, so a monitor of HDMI 1.4 may not know those. */
[[nodiscard]] constexpr std::uint8_t hdmi_number(const video_timing &mode, const edid_info &monitor) noexcept {
  if (mode.hdmi_vic != 0)
    return mode.hdmi_vic;
  if (monitor.hdmi.max_tmds_khz > 340'000 || monitor.hdmi.scdc) // is of HDMI 2.0
    return 0;
  switch (mode.vic) {
  case 95:
    return 1;
  case 94:
    return 2;
  case 93:
    return 3;
  case 98:
    return 4;
  default:
    return 0;
  }
}

} // namespace detail

/** @brief The AVI InfoFrame, which tells what the pixels are. HDMI needs it with each picture, DVI must not get it. */
[[nodiscard]] constexpr hdmi_packet avi_infoframe(const video_timing &mode, const picture_format &format,
                                                  const edid_info &monitor) noexcept {
  const std::uint8_t vic = detail::hdmi_number(mode, monitor) != 0 ? std::uint8_t{0} : mode.vic;
  detail::infoframe_writer out(2, vic >= 128 ? 3 : 2, 13);
  const bool rgb = format.encoding == pixel_encoding::rgb;
  constexpr reloco::array<std::uint8_t, 4> encodings{{0, 2, 1, 3}};
  const std::uint32_t encoding = encodings[static_cast<std::size_t>(format.encoding) & 3U];
  out.put(1, encoding << 5U | 0x10U | 2U); // bit 4: the next byte has the shape; 2: nothing is cut off at the edges

  unsigned matrix = 0; // none for RGB
  if (format.space == color_space::bt2020)
    matrix = 3; // is in the next byte
  else if (!rgb)
    matrix = format.space == color_space::bt601 || (format.space == color_space::standard && !is_high_definition(mode))
                 ? 1U
                 : 2U;
  const unsigned shape = mode.aspect == picture_aspect::r4_3 ? 1U : mode.aspect == picture_aspect::r16_9 ? 2U : 0U;
  out.put(2, matrix << 6U | shape << 4U | 8U); // 8: the picture fills this shape

  // Only those that say so may be told of the range. All others take the usual one.
  const unsigned range = format.range == color_range::full ? 2U : 1U;
  const unsigned rgb_range = rgb && monitor.rgb_range_selectable ? range : 0U;
  out.put(3, (format.space == color_space::bt2020 ? 6U << 4U : 0U) | rgb_range << 2U);
  out.put(4, vic);
  const unsigned ycbcr_range = !rgb && monitor.ycbcr_range_selectable && format.range == color_range::full ? 1U : 0U;
  out.put(5, ycbcr_range << 6U | (detail::pixels_are_doubled(vic) ? 1U : 0U));
  return out.finish();
}

/** @brief The InfoFrame that tells the number of a mode of HDMI 1.4. Nothing if @p mode does not need it. */
[[nodiscard]] constexpr reloco::optional<hdmi_packet> hdmi_vendor_infoframe(const video_timing &mode,
                                                                            const edid_info &monitor) noexcept {
  const std::uint8_t number = detail::hdmi_number(mode, monitor);
  if (number == 0)
    return reloco::nullopt;
  detail::infoframe_writer out(1, 1, 5);
  out.put_word(1, 0x0C03);
  out.put(4, 1U << 5U);
  out.put(5, number);
  return out.finish();
}

/** @brief The InfoFrame of HDMI 2.1 that asks a television to show pictures without the delay of its filters. */
[[nodiscard]] constexpr hdmi_packet low_latency_infoframe(bool on) noexcept {
  detail::infoframe_writer out(1, 1, 5);
  out.put_word(1, 0x5DD8);
  out.put(3, 0xC4);
  out.put(4, 1);
  out.put(5, on ? 2 : 0);
  return out.finish();
}

/** @brief The SPD InfoFrame: who the source is, for the menu of the monitor. 8 characters of the maker, 16 of the
 * product. */
[[nodiscard]] constexpr hdmi_packet spd_infoframe(reloco::string_view maker, reloco::string_view product,
                                                  spd_source kind) noexcept {
  detail::infoframe_writer out(3, 1, 25);
  for (std::size_t i = 0; i < 8 && i < maker.size(); ++i)
    out.put(1 + i, static_cast<unsigned char>(maker[i]));
  for (std::size_t i = 0; i < 16 && i < product.size(); ++i)
    out.put(9 + i, static_cast<unsigned char>(product[i]));
  out.put(25, static_cast<std::uint32_t>(kind));
  return out.finish();
}

/** @brief The audio InfoFrame for PCM: how many channels there are (2 to 8), and which loudspeakers they are for.
 *
 * @p speakers is the "channel allocation" of CTA-861: 0 is left and right, 0x0B is 5.1, and 0x13 is 7.1. */
[[nodiscard]] constexpr hdmi_packet audio_infoframe(std::uint8_t channels, std::uint8_t speakers) noexcept {
  detail::infoframe_writer out(4, 1, 10);
  out.put(1, channels >= 2 ? (channels - 1U) & 7U : 0U);
  out.put(4, speakers);
  return out.finish();
}

/** @brief What a picture with HDR was made for ("static metadata type 1"). 0 is unknown. */
struct hdr_metadata {
  bool hlg = false;                         ///< Hybrid log-gamma, otherwise it is PQ (SMPTE ST 2084).
  reloco::array<std::uint16_t, 8> colors{}; ///< x and y of green, blue, red and white, in 1/50000.
  std::uint16_t max_nits = 0;               ///< Brightest point of the screen that it was made on, in cd/m2.
  std::uint16_t min_nits = 0;               ///< Its darkest one, in 1/10000 cd/m2.
  std::uint16_t max_content = 0;            ///< Brightest pixel of all pictures.
  std::uint16_t max_average = 0;            ///< Brightest picture.
};

/** @brief The InfoFrame that turns HDR on. Without @p hdr it says that the picture is an ordinary one again. */
[[nodiscard]] constexpr hdmi_packet hdr_infoframe(const reloco::optional<hdr_metadata> &hdr) noexcept {
  detail::infoframe_writer out(7, 1, 26);
  if (!hdr)
    return out.finish();
  out.put(1, hdr->hlg ? 3 : 2);
  for (std::size_t i = 0; i < hdr->colors.size(); ++i)
    out.put_word(3 + 2 * i, hdr->colors[i]);
  out.put_word(19, hdr->max_nits);
  out.put_word(21, hdr->min_nits);
  out.put_word(23, hdr->max_content);
  out.put_word(25, hdr->max_average);
  return out.finish();
}

/** @brief The packet of DisplayPort that turns HDR on or off: the same InfoFrame, in another header. */
[[nodiscard]] constexpr dp_packet hdr_packet(const reloco::optional<hdr_metadata> &hdr) noexcept {
  const hdmi_packet from = hdr_infoframe(hdr);
  dp_packet out;
  out.header[1] = from.header[0];
  out.header[2] = std::byte{0x1D};        // 30 bytes
  out.header[3] = std::byte{0x13U << 2U}; // version 1.3 of such packets
  out.data[0] = from.header[1];
  out.data[1] = from.header[2];
  for (std::size_t i = 1; i <= 26; ++i)
    out.data[1 + i] = from.body[i];
  return out;
}

/** @brief The packet of DisplayPort for the sound, as `audio_infoframe()`. */
[[nodiscard]] constexpr dp_packet audio_packet(std::uint8_t channels, std::uint8_t speakers) noexcept {
  const hdmi_packet from = audio_infoframe(channels, speakers);
  dp_packet out;
  out.header[1] = from.header[0];
  out.header[2] = std::byte{0x1B};
  out.header[3] = std::byte{0x12U << 2U};
  for (std::size_t i = 1; i <= 10; ++i)
    out.data[i - 1] = from.body[i];
  return out;
}

/** @brief The packet of DisplayPort that tells what the pixels are ("VSC", with the colours of DisplayPort 1.3).
 *
 * It is needed for YCbCr 4:2:0 and BT.2020. For the others the MSA has bits (`dp_msa`), and a monitor that does not say
 * that it knows this packet only looks at those. */
[[nodiscard]] constexpr dp_packet vsc_packet(const picture_format &format) noexcept {
  dp_packet out;
  out.header[1] = std::byte{0x07};
  out.header[2] = std::byte{0x05};
  out.header[3] = std::byte{0x13};
  const bool rgb = format.encoding == pixel_encoding::rgb;
  unsigned colors = 0; // sRGB or BT.601
  if (format.space == color_space::bt2020)
    colors = rgb ? 6U : 7U;
  else if (!rgb && format.space != color_space::bt601)
    colors = 1; // BT.709
  out.data[16] = static_cast<std::byte>(static_cast<unsigned>(format.encoding) << 4U | colors);
  const unsigned depth = format.bits_per_color >= 16   ? 4U
                         : format.bits_per_color >= 12 ? 3U
                         : format.bits_per_color >= 10 ? 2U
                         : format.bits_per_color >= 8  ? 1U
                                                       : 0U;
  out.data[17] = static_cast<std::byte>(depth | (format.range == color_range::limited ? 0x80U : 0U));
  return out;
}

} // namespace structo::display
