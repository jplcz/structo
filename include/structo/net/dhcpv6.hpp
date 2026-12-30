// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file dhcpv6.hpp
 * @brief DHCPv6 messages (RFC 8415) of a client that asks for one address and for DNS servers. C++20 only.
 * `dhcpv6_client.hpp` is the client.
 */

#include "icmpv6.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

namespace structo::net {

inline constexpr std::uint16_t dhcpv6_client_port = 546;
inline constexpr std::uint16_t dhcpv6_server_port = 547;
/** @brief ff02::1:2: every DHCPv6 server and relay on the link. */
inline constexpr ipv6_address dhcpv6_servers{0xFF02, 0, 0, 0, 0, 0, 1, 2};
inline constexpr std::size_t dhcpv6_max_server_id = 130;
inline constexpr std::size_t dhcpv6_max_message_size = 256;

namespace dhcpv6_type {
inline constexpr std::uint8_t solicit = 1;
inline constexpr std::uint8_t advertise = 2;
inline constexpr std::uint8_t request = 3;
inline constexpr std::uint8_t renew = 5;
inline constexpr std::uint8_t rebind = 6;
inline constexpr std::uint8_t reply = 7;
inline constexpr std::uint8_t decline = 9;
inline constexpr std::uint8_t information_request = 11;
} // namespace dhcpv6_type

namespace dhcpv6_status {
inline constexpr std::uint16_t success = 0;
inline constexpr std::uint16_t no_addresses = 2;
inline constexpr std::uint16_t no_binding = 3;
inline constexpr std::uint16_t not_on_link = 4;
} // namespace dhcpv6_status

/** @brief What a client says. */
struct RELOCO_POINTER dhcpv6_request {
  std::uint8_t type = 0;
  std::uint32_t transaction = 0;            ///< 24 bits.
  hw::net_mac_address mac{};                ///< Who asks: our DUID is made from it.
  std::uint16_t elapsed = 0;                ///< Hundredths of a second since the first try.
  reloco::optional<ipv6_address> address{}; ///< The address it is about.
  span<const std::uint8_t> server_id{};     ///< Whom it is for; empty: anybody.
};

/** @brief What a server said; `server_id` views the message. */
struct RELOCO_POINTER dhcpv6_answer {
  std::uint8_t type = 0;
  std::uint32_t transaction = 0;
  bool for_us = false; ///< It names our DUID.
  bool rapid = false;  ///< A reply to a `solicit`, without the steps between.
  std::uint8_t preference = 0;
  std::uint16_t status = dhcpv6_status::success; ///< The first that is not success, of the message or the address.
  span<const std::uint8_t> server_id{};
  reloco::optional<ipv6_address> address{};
  std::uint32_t preferred_s = 0;
  std::uint32_t valid_s = 0;
  std::uint32_t renew_s = 0;  ///< T1; 0: the client's choice.
  std::uint32_t rebind_s = 0; ///< T2
  reloco::array<ipv6_address, 2> dns{};
};

namespace detail {

namespace dhcpv6_option {
inline constexpr std::uint16_t client_id = 1;
inline constexpr std::uint16_t server_id = 2;
inline constexpr std::uint16_t addresses = 3; ///< IA_NA
inline constexpr std::uint16_t address = 5;
inline constexpr std::uint16_t wanted = 6;
inline constexpr std::uint16_t preference = 7;
inline constexpr std::uint16_t elapsed = 8;
inline constexpr std::uint16_t status = 13;
inline constexpr std::uint16_t rapid = 14;
inline constexpr std::uint16_t dns = 23;
} // namespace dhcpv6_option

/** @brief Our DUID: of the link-layer address (DUID-LL). */
[[nodiscard]] constexpr reloco::array<std::uint8_t, 10> dhcpv6_client_id(const hw::net_mac_address &mac) noexcept {
  return {0, 3, 0, 1, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]};
}

struct RELOCO_POINTER dhcpv6_option_view {
  std::uint16_t code = 0;
  span<const std::uint8_t> data{};
};

/** Walks options that lie behind each other. */
class RELOCO_POINTER dhcpv6_options {
public:
  constexpr explicit dhcpv6_options(span<const std::uint8_t> d RELOCO_LIFETIMEBOUND) noexcept : rest_(d) {}
  /** @brief The next one; nothing at the end, or if it does not fit. */
  [[nodiscard]] constexpr reloco::optional<dhcpv6_option_view> next() noexcept {
    if (rest_.size() < 4)
      return reloco::nullopt;
    const std::size_t size = static_cast<std::size_t>((rest_[2] << 8) | rest_[3]);
    if (size > rest_.size() - 4)
      return reloco::nullopt;
    const dhcpv6_option_view o{static_cast<std::uint16_t>((rest_[0] << 8) | rest_[1]), rest_.subspan(4, size)};
    rest_ = rest_.subspan(4 + size);
    return o;
  }
  /** @brief Nothing is left over. */
  [[nodiscard]] constexpr bool at_end() const noexcept { return rest_.empty(); }

private:
  span<const std::uint8_t> rest_;
};

[[nodiscard]] constexpr std::uint32_t dhcpv6_be32(span<const std::uint8_t> d, std::size_t at) noexcept {
  return (std::uint32_t{d[at]} << 24) | (std::uint32_t{d[at + 1]} << 16) | (std::uint32_t{d[at + 2]} << 8) | d[at + 3];
}

/** Keeps the first status that is not success. */
inline void note_dhcpv6_status(span<const std::uint8_t> option, std::uint16_t &status) noexcept {
  if (option.size() >= 2 && status == dhcpv6_status::success)
    status = static_cast<std::uint16_t>((option[0] << 8) | option[1]);
}

/** Writes one thing behind the other. */
struct RELOCO_POINTER dhcpv6_writer {
  span<std::uint8_t> out;
  std::size_t at = 0;
  void put(std::uint32_t v, std::size_t bytes) noexcept {
    for (std::size_t i = bytes; i-- != 0;)
      out[at++] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
  }
  void put(span<const std::uint8_t> v) noexcept {
    out.subspan(at, v.size()).copy_from(v);
    at += v.size();
  }
  void option(std::uint16_t code, std::size_t size) noexcept {
    put(code, 2);
    put(static_cast<std::uint32_t>(size), 2);
  }
};

/** What the server says of our address: @p v is an IA_NA. */
RELOCO_NOINLINE inline void read_dhcpv6_lease(span<const std::uint8_t> v, dhcpv6_answer &a) noexcept {
  a.renew_s = dhcpv6_be32(v, 4);
  a.rebind_s = dhcpv6_be32(v, 8);
  dhcpv6_options inner(v.subspan(12));
  while (const auto i = inner.next()) {
    if (i->code == dhcpv6_option::status) {
      note_dhcpv6_status(i->data, a.status);
    } else if (i->code == dhcpv6_option::address && i->data.size() >= 24 && !a.address) {
      ipv6_address got;
      got.octets.as_span().copy_from(i->data.first(16));
      a.preferred_s = dhcpv6_be32(i->data, 16);
      a.valid_s = dhcpv6_be32(i->data, 20);
      if (a.valid_s != 0 && a.preferred_s <= a.valid_s)
        a.address = got;
    }
  }
}

} // namespace detail

/** @brief Writes @p r to @p out, which has room for `dhcpv6_max_message_size` bytes: its size, or
 * `error::out_of_range` if it does not fit. */
[[nodiscard]] inline result<std::size_t> build_dhcpv6(const dhcpv6_request &r, span<std::uint8_t> out) noexcept {
  if (out.size() < dhcpv6_max_message_size || r.server_id.size() > dhcpv6_max_server_id)
    return reloco::unexpected(error::out_of_range);
  namespace option = detail::dhcpv6_option;
  detail::dhcpv6_writer w{out};
  w.put(r.type, 1);
  w.put(r.transaction, 3);
  const auto id = detail::dhcpv6_client_id(r.mac);
  w.option(option::client_id, id.size());
  w.put(id.as_span());
  if (!r.server_id.empty()) {
    w.option(option::server_id, r.server_id.size());
    w.put(r.server_id);
  }
  w.option(option::elapsed, 2);
  w.put(r.elapsed, 2);
  if (r.type != dhcpv6_type::information_request) {
    w.option(option::addresses, r.address ? 40 : 12);
    w.put(1, 4); // the only one we have
    w.put(0, 4); // the times are the server's choice
    w.put(0, 4);
    if (r.address) {
      w.option(option::address, 24);
      w.put(r.address->octets.as_span());
      w.put(0, 4);
      w.put(0, 4);
    }
  }
  if (r.type == dhcpv6_type::solicit)
    w.option(option::rapid, 0);
  if (r.type != dhcpv6_type::decline) {
    w.option(option::wanted, 2);
    w.put(option::dns, 2);
  }
  return w.at;
}

/** @brief Decodes a server's message to the client with address @p mac. `error::invalid_argument` if it is truncated;
 * options it does not know are skipped. */
[[nodiscard]] inline result<dhcpv6_answer> parse_dhcpv6(span<const std::uint8_t> d RELOCO_LIFETIMEBOUND,
                                                        const hw::net_mac_address &mac) noexcept {
  if (d.size() < 4)
    return reloco::unexpected(error::invalid_argument);
  namespace option = detail::dhcpv6_option;
  result<dhcpv6_answer> out{dhcpv6_answer{}};
  dhcpv6_answer &a = *out;
  a.type = d[0];
  a.transaction = (std::uint32_t{d[1]} << 16) | (std::uint32_t{d[2]} << 8) | d[3];
  const auto id = detail::dhcpv6_client_id(mac);
  detail::dhcpv6_options options(d.subspan(4));
  while (const auto o = options.next()) {
    const span<const std::uint8_t> v = o->data;
    if (o->code == option::client_id) {
      a.for_us = v.size() == id.size();
      for (std::size_t i = 0; a.for_us && i < id.size(); ++i)
        a.for_us = v[i] == id[i];
    } else if (o->code == option::server_id && !v.empty() && v.size() <= dhcpv6_max_server_id) {
      a.server_id = v;
    } else if (o->code == option::preference && v.size() == 1) {
      a.preference = v[0];
    } else if (o->code == option::rapid) {
      a.rapid = true;
    } else if (o->code == option::status) {
      detail::note_dhcpv6_status(v, a.status);
    } else if (o->code == option::dns) {
      for (std::size_t i = 0; i < a.dns.size() && 16 * (i + 1) <= v.size(); ++i)
        a.dns[i].octets.as_span().copy_from(v.subspan(16 * i, 16));
    } else if (o->code == option::addresses && v.size() >= 12 && !a.address) {
      detail::read_dhcpv6_lease(v, a);
    }
  }
  if (!options.at_end())
    return reloco::unexpected(error::invalid_argument);
  return out;
}

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
