// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tcp.hpp
 * @brief TCP segments: decoding and building, with the options every implementation needs (maximum segment size and
 * window scale). `tcp_connection.hpp` is the protocol, `bootldr/tcp_socket.hpp` the sockets. C++20 only.
 */

#include "ip_address.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

namespace structo::net {

inline constexpr std::size_t tcp_header_size = 20; ///< Without options.
/** @brief The options that a SYN segment carries here. */
inline constexpr std::size_t tcp_syn_options_size = 8;

namespace tcp_flag {
inline constexpr std::uint8_t fin = 0x01;
inline constexpr std::uint8_t syn = 0x02;
inline constexpr std::uint8_t rst = 0x04;
inline constexpr std::uint8_t psh = 0x08;
inline constexpr std::uint8_t ack = 0x10;
} // namespace tcp_flag

/** @brief A decoded segment, or the header of one to build; `payload` views the buffer given to `parse_tcp`. */
struct RELOCO_POINTER tcp_segment {
  std::uint16_t src_port = 0;
  std::uint16_t dst_port = 0;
  std::uint32_t seq = 0;
  std::uint32_t ack = 0;
  std::uint8_t flags = 0;
  std::uint16_t window = 0; ///< As on the wire, before scaling.
  std::uint16_t mss = 0;    ///< 0: not said. Only SYN segments say it, and the scale.
  reloco::optional<std::uint8_t> window_scale{};
  span<const std::uint8_t> payload{};

  [[nodiscard]] constexpr bool has(std::uint8_t flag) const noexcept { return (flags & flag) != 0; }
  /** @brief How much of the sequence it takes: its data, and one each for SYN and FIN. */
  [[nodiscard]] constexpr std::uint32_t length() const noexcept {
    return static_cast<std::uint32_t>(payload.size()) + (has(tcp_flag::syn) ? 1 : 0) + (has(tcp_flag::fin) ? 1 : 0);
  }
};

/** @brief Whether sequence number @p a comes before @p b, modulo 2^32. */
[[nodiscard]] constexpr bool tcp_before(std::uint32_t a, std::uint32_t b) noexcept {
  return static_cast<std::int32_t>(a - b) < 0;
}

/** @brief Decodes the segment carried between @p src and @p dst. `error::invalid_argument` if it is truncated or its
 * checksum is wrong; options it does not know are skipped, malformed ones end the options. */
[[nodiscard]] inline result<tcp_segment> parse_tcp(span<const std::uint8_t> d RELOCO_LIFETIMEBOUND,
                                                   const ip_address &src, const ip_address &dst) noexcept {
  if (d.size() < tcp_header_size)
    return reloco::unexpected(error::invalid_argument);
  const std::size_t header = static_cast<std::size_t>(d[12] >> 4) * 4;
  if (header < tcp_header_size || header > d.size() ||
      internet_checksum(d, ip_pseudo_header_sum(src, dst, ip_proto_tcp, d.size())) != 0)
    return reloco::unexpected(error::invalid_argument);
  const auto be16 = [&d](std::size_t i) noexcept { return static_cast<std::uint16_t>((d[i] << 8) | d[i + 1]); };
  tcp_segment s;
  s.src_port = be16(0);
  s.dst_port = be16(2);
  s.seq = (std::uint32_t{be16(4)} << 16) | be16(6);
  s.ack = (std::uint32_t{be16(8)} << 16) | be16(10);
  s.flags = d[13] & 0x3F;
  s.window = be16(14);
  s.payload = d.subspan(header);
  for (std::size_t i = tcp_header_size; i < header;) {
    const std::uint8_t kind = d[i];
    if (kind == 1) { // padding
      ++i;
      continue;
    }
    if (kind == 0 || i + 1 >= header || d[i + 1] < 2 || i + d[i + 1] > header)
      break;
    if (kind == 2 && d[i + 1] == 4)
      s.mss = be16(i + 2);
    else if (kind == 3 && d[i + 1] == 3)
      s.window_scale = d[i + 2] < 14 ? d[i + 2] : std::uint8_t{14};
    i += d[i + 1];
  }
  return s;
}

/** @brief The size of the header `build_tcp` writes for @p s. */
[[nodiscard]] constexpr std::size_t tcp_header_length(const tcp_segment &s) noexcept {
  return tcp_header_size + (s.has(tcp_flag::syn) ? tcp_syn_options_size : 0);
}

/**
 * @brief Writes the header of @p s, whose @p payload_size bytes of data are already in @p out behind it: at
 * `tcp_header_length(s)`. Returns the segment's size, or `error::out_of_range` if @p out is too small. `s.payload` is
 * not looked at.
 */
[[nodiscard]] inline result<std::size_t> build_tcp(const tcp_segment &s, std::size_t payload_size,
                                                   const ip_address &src, const ip_address &dst,
                                                   span<std::uint8_t> out) noexcept {
  const std::size_t header = tcp_header_length(s);
  const std::size_t total = reloco::saturating_sum(header, payload_size);
  if (total > 0xFFFF - ipv4_header_size || out.size() < total)
    return reloco::unexpected(error::out_of_range);
  const auto put16 = [&out](std::size_t i, std::uint32_t v) noexcept {
    out[i] = static_cast<std::uint8_t>(v >> 8);
    out[i + 1] = static_cast<std::uint8_t>(v);
  };
  put16(0, s.src_port);
  put16(2, s.dst_port);
  put16(4, s.seq >> 16);
  put16(6, s.seq);
  put16(8, s.ack >> 16);
  put16(10, s.ack);
  out[12] = static_cast<std::uint8_t>(header / 4 << 4);
  out[13] = s.flags;
  put16(14, s.window);
  put16(16, 0);
  put16(18, 0);
  if (s.has(tcp_flag::syn)) {
    out[20] = 2;
    out[21] = 4;
    put16(22, s.mss);
    // The scale, or the same room in padding.
    out[24] = s.window_scale ? 3 : 1;
    out[25] = s.window_scale ? 3 : 1;
    out[26] = s.window_scale ? *s.window_scale : std::uint8_t{1};
    out[27] = 1;
  }
  put16(16, internet_checksum(span<const std::uint8_t>(out.first(total)),
                              ip_pseudo_header_sum(src, dst, ip_proto_tcp, total)));
  return total;
}

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
