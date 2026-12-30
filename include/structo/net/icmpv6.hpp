// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file icmpv6.hpp
 * @brief ICMPv6 messages (RFC 4443), and those of neighbour discovery (RFC 4861) among them. C++20 only.
 * `ipv6_interface.hpp` is the protocol they belong to.
 *
 * @code
 * // `pkt` is an ipv6_packet whose protocol is ip_proto_icmpv6.
 * const auto m = structo::net::parse_icmpv6(pkt.payload, pkt.header.src, pkt.header.dst); // checks the checksum
 * if (m && m->type == structo::net::icmpv6_type::echo_request)
 *   reply(m->rest, m->body); // `rest`: the four bytes behind the checksum, here id and sequence number
 * @endcode
 */

#include "ipv6.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/optional.hpp>

namespace structo::net {

inline constexpr std::size_t icmpv6_header_size = 8;

namespace icmpv6_type {
inline constexpr std::uint8_t destination_unreachable = 1;
inline constexpr std::uint8_t packet_too_big = 2; ///< `rest` is the MTU; the body, the start of the packet.
inline constexpr std::uint8_t time_exceeded = 3;
inline constexpr std::uint8_t parameter_problem = 4;
inline constexpr std::uint8_t echo_request = 128;
inline constexpr std::uint8_t echo_reply = 129;
inline constexpr std::uint8_t listener_query = 130;
inline constexpr std::uint8_t router_solicitation = 133;
inline constexpr std::uint8_t router_advertisement = 134;
inline constexpr std::uint8_t neighbor_solicitation = 135;
inline constexpr std::uint8_t neighbor_advertisement = 136;
inline constexpr std::uint8_t redirect = 137;
inline constexpr std::uint8_t listener_report_v2 = 143;
} // namespace icmpv6_type

/** @brief A decoded message; `body` views the buffer given to `parse_icmpv6`. */
struct RELOCO_POINTER icmpv6_message {
  std::uint8_t type = 0;
  std::uint8_t code = 0;
  std::uint32_t rest = 0; ///< The four bytes behind the checksum.
  span<const std::uint8_t> body{};
};

/** @brief Decodes the message carried from @p src to @p dst; `error::invalid_argument` if it is truncated or its
 * checksum is wrong. */
[[nodiscard]] inline result<icmpv6_message> parse_icmpv6(span<const std::uint8_t> m RELOCO_LIFETIMEBOUND,
                                                         const ipv6_address &src, const ipv6_address &dst) noexcept {
  if (m.size() < icmpv6_header_size ||
      internet_checksum(m, ipv6_pseudo_header_sum(src, dst, ip_proto_icmpv6, m.size())) != 0)
    return reloco::unexpected(error::invalid_argument);
  icmpv6_message out;
  out.type = m[0];
  out.code = m[1];
  out.rest = (std::uint32_t{m[4]} << 24) | (std::uint32_t{m[5]} << 16) | (std::uint32_t{m[6]} << 8) | m[7];
  out.body = m.subspan(icmpv6_header_size);
  return out;
}

/** @brief Writes the header of a message whose @p body_size bytes are already in @p out behind it: the size of both,
 * or `error::out_of_range` if they do not fit. */
[[nodiscard]] inline result<std::size_t> build_icmpv6(std::uint8_t type, std::uint8_t code, std::uint32_t rest,
                                                      std::size_t body_size, const ipv6_address &src,
                                                      const ipv6_address &dst, span<std::uint8_t> out) noexcept {
  if (out.size() < icmpv6_header_size || out.size() - icmpv6_header_size < body_size)
    return reloco::unexpected(error::out_of_range);
  const std::size_t total = icmpv6_header_size + body_size;
  out[0] = type;
  out[1] = code;
  out[2] = out[3] = 0;
  for (std::size_t i = 0; i < 4; ++i)
    out[4 + i] = static_cast<std::uint8_t>((rest >> (24 - 8 * i)) & 0xFF);
  const std::uint16_t sum = internet_checksum(span<const std::uint8_t>(out.first(total)),
                                              ipv6_pseudo_header_sum(src, dst, ip_proto_icmpv6, total));
  out[2] = static_cast<std::uint8_t>(sum >> 8);
  out[3] = static_cast<std::uint8_t>(sum & 0xFF);
  return total;
}

namespace nd_option_type {
inline constexpr std::uint8_t source_link_address = 1;
inline constexpr std::uint8_t target_link_address = 2;
inline constexpr std::uint8_t prefix_information = 3;
inline constexpr std::uint8_t mtu = 5;
inline constexpr std::uint8_t dns_servers = 25; ///< RFC 8106
} // namespace nd_option_type

/** @brief An option of a neighbour discovery message: all of it, its type and length included. */
struct RELOCO_POINTER nd_option {
  std::uint8_t type = 0;
  span<const std::uint8_t> bytes{};
};

/** @brief Walks the options of a neighbour discovery message. */
class RELOCO_POINTER nd_options {
public:
  constexpr nd_options() noexcept = default;
  constexpr explicit nd_options(span<const std::uint8_t> options RELOCO_LIFETIMEBOUND) noexcept : rest_(options) {}

  /** @brief All of them fit: a message where they do not is to be ignored as a whole. */
  [[nodiscard]] constexpr bool valid() const noexcept {
    for (std::size_t i = 0; i < rest_.size();) {
      if (rest_.size() - i < 8 || rest_[i + 1] == 0 || std::size_t{rest_[i + 1]} * 8 > rest_.size() - i)
        return false;
      i += std::size_t{rest_[i + 1]} * 8;
    }
    return true;
  }
  /** @brief The next one; nothing at the end, or where the rest is damaged. */
  [[nodiscard]] constexpr reloco::optional<nd_option> next() noexcept {
    if (rest_.size() < 8 || rest_[1] == 0 || std::size_t{rest_[1]} * 8 > rest_.size())
      return reloco::nullopt;
    const std::size_t size = std::size_t{rest_[1]} * 8;
    const nd_option o{rest_[0], rest_.first(size)};
    rest_ = rest_.subspan(size);
    return o;
  }
  /** @brief The Ethernet address in the first option of type @p type. */
  [[nodiscard]] constexpr reloco::optional<hw::net_mac_address> link_address(std::uint8_t type) const noexcept {
    nd_options walk = *this;
    while (const auto o = walk.next())
      if (o->type == type)
        return hw::net_mac_address{o->bytes[2], o->bytes[3], o->bytes[4], o->bytes[5], o->bytes[6], o->bytes[7]};
    return reloco::nullopt;
  }

private:
  span<const std::uint8_t> rest_{};
};

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
