// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ipv6.hpp
 * @brief IPv6 (RFC 8200) without allocation: `ipv6_address`, header parse and build, and the addresses that neighbour
 * discovery is made of. C++20 only.
 *
 * On receive, hop-by-hop, destination and routing headers are skipped; fragments are rejected
 * (`error::unsupported_operation`), as `parse_ipv4` does. None of these are generated, but for the one that multicast
 * listener reports need.
 *
 * @code
 * using namespace structo::net;
 * constexpr ipv6_address me{0x2001, 0xdb8, 0, 0, 0, 0, 0, 2};
 *
 * auto pkt = parse_ipv6(datagram);
 * if (pkt && pkt->header.dst == me && pkt->header.protocol == ip_proto_udp)
 *   handle_udp(pkt->payload);
 * @endcode
 */

#include "ipv4.hpp"

#if RELOCO_HAS_COROUTINES

#include "../hw/net_device_ref.hpp"

namespace structo::net {

inline constexpr std::uint8_t ip_proto_hop_by_hop = 0;
inline constexpr std::uint8_t ip_proto_routing = 43;
inline constexpr std::uint8_t ip_proto_fragment = 44;
inline constexpr std::uint8_t ip_proto_icmpv6 = 58;
inline constexpr std::uint8_t ip_proto_no_next = 59;
inline constexpr std::uint8_t ip_proto_destination_options = 60;

inline constexpr std::uint16_t ipv6_ethertype = 0x86DD;
inline constexpr std::size_t ipv6_header_size = 40;
/** @brief The largest datagram that every link carries (RFC 8200, section 5). */
inline constexpr std::size_t ipv6_min_mtu = 1280;

/** @brief IPv6 address in network byte order. */
struct ipv6_address {
  reloco::array<std::uint8_t, 16> octets{};

  constexpr ipv6_address() noexcept = default;
  constexpr explicit ipv6_address(const reloco::array<std::uint8_t, 16> &bytes) noexcept : octets(bytes) {}
  /** @brief The eight groups of its text form. */
  constexpr ipv6_address(std::uint16_t a, std::uint16_t b, std::uint16_t c, std::uint16_t d, std::uint16_t e,
                         std::uint16_t f, std::uint16_t g, std::uint16_t h) noexcept
      : octets{high(a), low(a), high(b), low(b), high(c), low(c), high(d), low(d),
               high(e), low(e), high(f), low(f), high(g), low(g), high(h), low(h)} {}

  [[nodiscard]] constexpr bool is_unspecified() const noexcept { return *this == ipv6_address{}; }
  [[nodiscard]] constexpr bool is_loopback() const noexcept { return *this == ipv6_address{0, 0, 0, 0, 0, 0, 0, 1}; }
  [[nodiscard]] constexpr bool is_multicast() const noexcept { return octets[0] == 0xFF; }
  /** @brief fe80::/10: good on one link only. */
  [[nodiscard]] constexpr bool is_link_local() const noexcept {
    return octets[0] == 0xFE && (octets[1] & 0xC0) == 0x80;
  }
  /** @brief Whether the first @p bits (0 to 128) are those of @p prefix. */
  [[nodiscard]] constexpr bool matches(const ipv6_address &prefix, std::size_t bits) const noexcept {
    return common_bits(prefix) >= bits;
  }
  /** @brief How many bits at the start are the same in both. */
  [[nodiscard]] constexpr std::size_t common_bits(const ipv6_address &other) const noexcept {
    for (std::size_t i = 0; i < 16; ++i)
      for (std::size_t bit = 0; bit < 8; ++bit)
        if ((((octets[i] ^ other.octets[i]) << bit) & 0x80) != 0)
          return i * 8 + bit;
    return 128;
  }

  [[nodiscard]] friend constexpr bool operator==(const ipv6_address &a, const ipv6_address &b) noexcept {
    return a.octets == b.octets;
  }
  [[nodiscard]] friend constexpr bool operator!=(const ipv6_address &a, const ipv6_address &b) noexcept {
    return !(a == b);
  }

private:
  [[nodiscard]] static constexpr std::uint8_t high(std::uint16_t v) noexcept {
    return static_cast<std::uint8_t>(v >> 8);
  }
  [[nodiscard]] static constexpr std::uint8_t low(std::uint16_t v) noexcept {
    return static_cast<std::uint8_t>(v & 0xFF);
  }
};

/** @brief ff02::1: every node on the link. */
inline constexpr ipv6_address ipv6_all_nodes{0xFF02, 0, 0, 0, 0, 0, 0, 1};
/** @brief ff02::2: every router on the link. */
inline constexpr ipv6_address ipv6_all_routers{0xFF02, 0, 0, 0, 0, 0, 0, 2};

/** @brief The group in which a node listens for questions about its address @p a: ff02::1:ffXX:XXXX. */
[[nodiscard]] constexpr ipv6_address solicited_node_group(const ipv6_address &a) noexcept {
  ipv6_address g{0xFF02, 0, 0, 0, 0, 1, 0xFF00, 0};
  for (std::size_t i = 13; i < 16; ++i)
    g.octets[i] = a.octets[i];
  return g;
}

/** @brief The Ethernet address of a group: 33:33 and its last 32 bits (RFC 2464). */
[[nodiscard]] constexpr hw::net_mac_address ipv6_multicast_mac(const ipv6_address &group) noexcept {
  return {0x33, 0x33, group.octets[12], group.octets[13], group.octets[14], group.octets[15]};
}

/** @brief @p prefix with the last 64 bits made from @p mac (modified EUI-64, RFC 4291). */
[[nodiscard]] constexpr ipv6_address ipv6_from_mac(const ipv6_address &prefix,
                                                   const hw::net_mac_address &mac) noexcept {
  ipv6_address a = prefix;
  a.octets[8] = static_cast<std::uint8_t>(mac[0] ^ 0x02);
  a.octets[9] = mac[1];
  a.octets[10] = mac[2];
  a.octets[11] = 0xFF;
  a.octets[12] = 0xFE;
  a.octets[13] = mac[3];
  a.octets[14] = mac[4];
  a.octets[15] = mac[5];
  return a;
}

/** @brief Partial sum of the pseudo-header of TCP, UDP and ICMPv6, to pass as `internet_checksum`'s `initial`. */
[[nodiscard]] constexpr std::uint32_t ipv6_pseudo_header_sum(const ipv6_address &src, const ipv6_address &dst,
                                                             std::uint8_t protocol, std::size_t length) noexcept {
  std::uint32_t sum = protocol + static_cast<std::uint32_t>(length >> 16) + static_cast<std::uint32_t>(length & 0xFFFF);
  for (std::size_t i = 0; i < 16; i += 2) {
    sum += static_cast<std::uint32_t>((src.octets[i] << 8) | src.octets[i + 1]);
    sum += static_cast<std::uint32_t>((dst.octets[i] << 8) | dst.octets[i + 1]);
  }
  return sum;
}

/** @brief The fields of an IPv6 header. */
struct ipv6_header {
  std::uint8_t protocol = 0; ///< What the payload is, behind any extension headers.
  std::uint8_t hop_limit = 64;
  std::uint8_t traffic_class = 0;
  std::uint32_t flow_label = 0;
  ipv6_address src{};
  ipv6_address dst{};
};

/** @brief A validated packet; `payload` views the buffer passed to `parse_ipv6`. */
struct RELOCO_POINTER ipv6_packet {
  ipv6_header header;
  span<const std::uint8_t> payload;
};

namespace detail {

/** @brief Whether every option of an options header may be skipped by who does not know it. */
[[nodiscard]] constexpr bool ipv6_options_skippable(span<const std::uint8_t> options) noexcept {
  for (std::size_t i = 0; i < options.size();) {
    const std::uint8_t type = options[i];
    if (type == 0) { // one byte of padding
      ++i;
      continue;
    }
    if (i + 2 > options.size() || i + 2 + options[i + 1] > options.size() || (type & 0xC0) != 0)
      return false;
    i += std::size_t{2} + options[i + 1];
  }
  return true;
}

} // namespace detail

/**
 * @brief Validates and decodes an IPv6 packet, past its extension headers. Fails with `error::invalid_argument`
 * (truncated, wrong version, headers that do not fit or are out of place) or `error::unsupported_operation` (a
 * fragment, a route that goes on, an option that must not be skipped). Padding of the link behind the packet is
 * ignored.
 */
[[nodiscard]] inline result<ipv6_packet> parse_ipv6(span<const std::uint8_t> p RELOCO_LIFETIMEBOUND) noexcept {
  if (p.size() < ipv6_header_size || (p[0] >> 4) != 6)
    return reloco::unexpected(error::invalid_argument);
  const std::size_t length = static_cast<std::size_t>((p[4] << 8) | p[5]);
  if (length > p.size() - ipv6_header_size)
    return reloco::unexpected(error::invalid_argument);
  ipv6_packet out;
  out.header.traffic_class = static_cast<std::uint8_t>((p[0] << 4) | (p[1] >> 4));
  out.header.flow_label = (std::uint32_t{p[1] & 0x0FU} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
  out.header.hop_limit = p[7];
  out.header.src.octets.as_span().copy_from(p.subspan(8, 16));
  out.header.dst.octets.as_span().copy_from(p.subspan(24, 16));
  span<const std::uint8_t> rest = p.subspan(ipv6_header_size, length);
  std::uint8_t next = p[6];
  for (bool first = true;; first = false) {
    if (next != ip_proto_hop_by_hop && next != ip_proto_routing && next != ip_proto_fragment &&
        next != ip_proto_destination_options)
      break;
    if (rest.size() < 8 || (next == ip_proto_hop_by_hop && !first))
      return reloco::unexpected(error::invalid_argument);
    std::size_t size = 8;
    if (next == ip_proto_fragment) {
      if (((rest[2] << 8 | rest[3]) & 0xFFF9) != 0) // an offset, or more to come; without either it is the whole packet
        return reloco::unexpected(error::unsupported_operation);
    } else {
      size += std::size_t{rest[1]} * 8;
      if (size > rest.size())
        return reloco::unexpected(error::invalid_argument);
      if (next == ip_proto_routing ? rest[3] != 0 : !detail::ipv6_options_skippable(rest.subspan(2, size - 2)))
        return reloco::unexpected(error::unsupported_operation);
    }
    next = rest[0];
    rest = rest.subspan(size);
  }
  out.header.protocol = next;
  out.payload = rest;
  return out;
}

/** @brief Writes the header of a packet whose @p payload_size bytes follow it in @p out: their size together, or
 * `error::out_of_range` if they do not fit. */
[[nodiscard]] inline result<std::size_t> build_ipv6_header(const ipv6_header &h, std::size_t payload_size,
                                                           span<std::uint8_t> out) noexcept {
  if (payload_size > 0xFFFF || out.size() < ipv6_header_size || out.size() - ipv6_header_size < payload_size)
    return reloco::unexpected(error::out_of_range);
  out[0] = static_cast<std::uint8_t>(0x60 | (h.traffic_class >> 4));
  out[1] = static_cast<std::uint8_t>(((h.traffic_class << 4) & 0xF0) | ((h.flow_label >> 16) & 0x0F));
  out[2] = static_cast<std::uint8_t>((h.flow_label >> 8) & 0xFF);
  out[3] = static_cast<std::uint8_t>(h.flow_label & 0xFF);
  out[4] = static_cast<std::uint8_t>(payload_size >> 8);
  out[5] = static_cast<std::uint8_t>(payload_size & 0xFF);
  out[6] = h.protocol;
  out[7] = h.hop_limit;
  out.subspan(8, 16).copy_from(h.src.octets.as_span());
  out.subspan(24, 16).copy_from(h.dst.octets.as_span());
  return ipv6_header_size + payload_size;
}

/** @brief Writes a header and @p payload into @p out, which must not overlap it: the size of both. */
[[nodiscard]] inline result<std::size_t> build_ipv6(const ipv6_header &h, span<const std::uint8_t> payload,
                                                    span<std::uint8_t> out) noexcept {
  const auto total = build_ipv6_header(h, payload.size(), out);
  if (total)
    out.subspan(ipv6_header_size, payload.size()).copy_from(payload);
  return total;
}

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
