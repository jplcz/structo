// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file dhcpv6_client.hpp
 * @brief `structo::net::dhcpv6_client`: gets an address and DNS servers from a DHCPv6 server (RFC 8415), as a state
 * machine without I/O. C++20 only.
 *
 * Routers say whether there is something to ask for: see `follow`. The lease is renewed in time, and an address that
 * another node turns out to have is declined. As everywhere in the stack, times are milliseconds of the caller's clock,
 * and `poll` is to be called periodically.
 *
 * @code
 * structo::net::dhcpv6_client dhcp{mac, seed};
 *
 * // On every tick, with `v6` the interface:
 * dhcp.follow(v6);
 * if (const auto message = dhcp.poll(now))
 *   send_udp(546, structo::net::dhcpv6_servers, 547, *message);  // from the link-local address
 *
 * // For each packet received:
 * if (dhcp.on_packet(packet, now)) { dhcp.apply(v6); continue; }
 * @endcode
 */

#include "dhcpv6.hpp"
#include "ip_address.hpp"
#include "ipv6_interface.hpp"
#include "udp.hpp"

#if RELOCO_HAS_COROUTINES

namespace structo::net {

enum class dhcpv6_state : std::uint8_t {
  idle,
  soliciting,
  requesting,
  bound,
  renewing,
  rebinding,
  declining,
  informing, ///< Asking for DNS servers only.
  informed,
};

class dhcpv6_client {
public:
  /** @param seed Of the transaction numbers: something that differs between devices. */
  dhcpv6_client(const hw::net_mac_address &mac, std::uint32_t seed) noexcept : mac_(mac), random_(seed | 1U) {}

  [[nodiscard]] dhcpv6_state state() const noexcept { return state_; }
  /** @brief The leased address. */
  [[nodiscard]] reloco::optional<ipv6_address> address() const noexcept { return address_; }
  /** @brief The DNS server number @p i, from 0. */
  [[nodiscard]] reloco::optional<ipv6_address> dns_server(std::size_t i) const noexcept {
    if (i >= dns_.size() || dns_[i].is_unspecified())
      return reloco::nullopt;
    return dns_[i];
  }

  /** @brief Asks for an address, and DNS servers with it. */
  void start() noexcept {
    drop();
    enter(dhcpv6_state::soliciting);
  }
  /** @brief Asks for DNS servers only. */
  void start_information() noexcept {
    drop();
    enter(dhcpv6_state::informing);
  }
  /** @brief Forgets the lease. */
  void stop() noexcept {
    drop();
    state_ = dhcpv6_state::idle;
  }

  /** @brief Does what the routers of @p v6 say: asks for an address, for settings only, or for nothing. Then `apply`.
   */
  void follow(ipv6_interface &v6) noexcept {
    const bool has_address_state =
        state_ != dhcpv6_state::idle && state_ != dhcpv6_state::informing && state_ != dhcpv6_state::informed;
    if (!v6.link_local())
      return; // nothing to send from
    if (v6.managed() && !has_address_state)
      start();
    else if (!v6.managed() && v6.other_configuration() && state_ == dhcpv6_state::idle)
      start_information();
    apply(v6);
  }

  /** @brief Gives the leased address to @p v6, or takes it away if it is lost. Declines it if another node has it. */
  void apply(ipv6_interface &v6) noexcept {
    if (address_ && applied_ == address_ && v6.state_of(*address_) == ipv6_address_state::duplicate) {
      (void)v6.remove_address(*address_);
      applied_.reset();
      changed_ = false;
      enter(dhcpv6_state::declining);
      return;
    }
    if (!changed_)
      return;
    changed_ = false;
    if (applied_ && applied_ != address_)
      (void)v6.remove_address(*applied_);
    applied_.reset();
    if (address_ && v6.add_address(*address_, 128, preferred_s_, valid_s_))
      applied_ = address_;
  }

  /**
   * @brief The message to send now, from UDP port 546 of the link-local address to port 547 of `dhcpv6_servers`, or
   * `error::try_again` if none is due. Valid until the next call.
   */
  [[nodiscard]] result<span<const std::uint8_t>> poll(std::uint64_t now) noexcept RELOCO_LIFETIMEBOUND {
    if (state_ == dhcpv6_state::bound && now >= renew_at_ms_)
      enter(dhcpv6_state::renewing);
    if (state_ == dhcpv6_state::renewing && now >= rebind_at_ms_)
      enter(dhcpv6_state::rebinding);
    if ((state_ == dhcpv6_state::renewing || state_ == dhcpv6_state::rebinding) && now >= end_at_ms_)
      start();
    if (state_ == dhcpv6_state::informed && now >= renew_at_ms_)
      enter(dhcpv6_state::informing);
    if (state_ == dhcpv6_state::idle || state_ == dhcpv6_state::bound || state_ == dhcpv6_state::informed)
      return reloco::unexpected(error::try_again);
    if (tries_ != 0 && now < next_ms_)
      return reloco::unexpected(error::try_again);
    if (state_ == dhcpv6_state::soliciting && server_size_ != 0) // the best offer has been waited for
      enter(dhcpv6_state::requesting);
    if ((state_ == dhcpv6_state::requesting && tries_ >= 10) || (state_ == dhcpv6_state::declining && tries_ >= 4))
      start();
    return emit(now);
  }

  /** @brief Takes a received packet if it is a DHCPv6 message: true. Call `apply` then. */
  bool on_packet(const ip_packet &p, std::uint64_t now) noexcept {
    if (p.protocol != ip_proto_udp || !p.src.is_ipv6())
      return false;
    const auto udp = parse_udp(p.payload, p.src, p.dst);
    if (!udp || udp->dst_port != dhcpv6_client_port)
      return false;
    const auto a = parse_dhcpv6(udp->payload, mac_);
    if (!a || !a->for_us || a->transaction != transaction_ || a->server_id.empty() || tries_ == 0)
      return true;
    if (a->type == dhcpv6_type::advertise)
      on_offer(*a, now);
    else if (a->type == dhcpv6_type::reply)
      on_reply(*a, now);
    return true;
  }

private:
  static constexpr std::uint64_t never = ~std::uint64_t{0};

  struct timing {
    std::uint32_t first_ms, most_ms;
  };
  [[nodiscard]] static constexpr timing timing_of(dhcpv6_state s) noexcept {
    switch (s) {
    case dhcpv6_state::requesting:
      return {1000, 30'000};
    case dhcpv6_state::renewing:
    case dhcpv6_state::rebinding:
      return {10'000, 600'000};
    case dhcpv6_state::declining:
      return {1000, 8000};
    default:
      return {1000, 3'600'000};
    }
  }
  [[nodiscard]] static constexpr std::uint8_t type_of(dhcpv6_state s) noexcept {
    switch (s) {
    case dhcpv6_state::requesting:
      return dhcpv6_type::request;
    case dhcpv6_state::renewing:
      return dhcpv6_type::renew;
    case dhcpv6_state::rebinding:
      return dhcpv6_type::rebind;
    case dhcpv6_state::declining:
      return dhcpv6_type::decline;
    case dhcpv6_state::informing:
      return dhcpv6_type::information_request;
    default:
      return dhcpv6_type::solicit;
    }
  }

  [[nodiscard]] std::uint32_t random() noexcept { // xorshift: only spreads clients and numbers their questions
    random_ ^= random_ << 13;
    random_ ^= random_ >> 17;
    random_ ^= random_ << 5;
    return random_;
  }
  void enter(dhcpv6_state s) noexcept {
    state_ = s;
    tries_ = 0;
    transaction_ = random() & 0xFFFFFF;
    if (s == dhcpv6_state::soliciting) {
      server_size_ = 0;
      preference_ = 0;
    }
  }
  /** Forgets the lease. */
  void drop() noexcept {
    changed_ = changed_ || address_.has_value();
    address_.reset();
    offered_.reset();
    dns_ = {};
    server_size_ = 0;
  }
  void keep_server(const dhcpv6_answer &a) noexcept {
    server_.as_span().first(a.server_id.size()).copy_from(a.server_id);
    server_size_ = a.server_id.size();
  }

  void on_offer(const dhcpv6_answer &a, std::uint64_t now) noexcept {
    if (state_ != dhcpv6_state::soliciting || !a.address || a.status != dhcpv6_status::success ||
        (server_size_ != 0 && a.preference <= preference_))
      return;
    keep_server(a);
    preference_ = a.preference;
    offered_ = a.address;
    if (a.preference == 255 || tries_ > 1) // this one, without waiting for others
      next_ms_ = now;
  }
  void on_reply(const dhcpv6_answer &a, std::uint64_t now) noexcept {
    if (state_ == dhcpv6_state::declining) {
      start();
      return;
    }
    if (state_ == dhcpv6_state::informing) {
      dns_ = a.dns;
      state_ = dhcpv6_state::informed;
      renew_at_ms_ = now + std::uint64_t{86'400'000};
      return;
    }
    if (state_ == dhcpv6_state::soliciting ? !a.rapid
                                           : (state_ != dhcpv6_state::requesting && state_ != dhcpv6_state::renewing &&
                                              state_ != dhcpv6_state::rebinding))
      return;
    if (a.status == dhcpv6_status::not_on_link || a.status == dhcpv6_status::no_addresses) {
      if (state_ != dhcpv6_state::soliciting)
        start();
      return;
    }
    if (a.status == dhcpv6_status::no_binding && state_ != dhcpv6_state::requesting) {
      if (state_ == dhcpv6_state::soliciting)
        return;
      keep_server(a);
      offered_ = address_;
      enter(dhcpv6_state::requesting);
      return;
    }
    if (a.status != dhcpv6_status::success || !a.address)
      return; // asked again later
    keep_server(a);
    address_ = a.address;
    dns_ = a.dns;
    preferred_s_ = a.preferred_s;
    valid_s_ = a.valid_s;
    changed_ = true;
    std::uint32_t t1 = a.renew_s;
    std::uint32_t t2 = a.rebind_s;
    if (t1 == 0 || t1 >= a.valid_s)
      t1 = a.preferred_s / 2;
    if (t2 < t1 || t2 >= a.valid_s)
      t2 = a.preferred_s / 5 * 4;
    const bool endless = a.valid_s == ipv6_forever;
    renew_at_ms_ = endless ? never : now + std::uint64_t{t1 == 0 ? 1U : t1} * 1000;
    rebind_at_ms_ = endless ? never : now + std::uint64_t{t2 == 0 ? 1U : t2} * 1000;
    end_at_ms_ = endless ? never : now + std::uint64_t{a.valid_s} * 1000;
    state_ = dhcpv6_state::bound;
  }

  [[nodiscard]] result<span<const std::uint8_t>> emit(std::uint64_t now) noexcept RELOCO_LIFETIMEBOUND {
    const timing t = timing_of(state_);
    if (tries_ == 0) {
      began_ms_ = now;
      wait_ms_ = t.first_ms;
    } else {
      wait_ms_ = wait_ms_ < t.most_ms / 2 ? wait_ms_ * 2 : t.most_ms;
    }
    if (tries_ != 0xFF)
      ++tries_;
    const std::uint32_t tenth = wait_ms_ / 10;
    next_ms_ = now + wait_ms_ - tenth + random() % (2 * tenth);
    dhcpv6_request r;
    r.type = type_of(state_);
    r.transaction = transaction_;
    r.mac = mac_;
    const std::uint64_t elapsed = (now - began_ms_) / 10;
    r.elapsed = static_cast<std::uint16_t>(elapsed < 0xFFFF ? elapsed : 0xFFFF);
    if (state_ == dhcpv6_state::requesting)
      r.address = offered_;
    else if (state_ != dhcpv6_state::soliciting && state_ != dhcpv6_state::informing)
      r.address = address_;
    if (state_ == dhcpv6_state::requesting || state_ == dhcpv6_state::renewing || state_ == dhcpv6_state::declining)
      r.server_id = server_.as_span().first(server_size_);
    RELOCO_ASSIGN_OR_RETURN(const std::size_t n, build_dhcpv6(r, message_.as_span()));
    return span<const std::uint8_t>(message_.as_span()).first(n);
  }

  hw::net_mac_address mac_;
  dhcpv6_state state_ = dhcpv6_state::idle;
  std::uint8_t tries_ = 0;
  std::uint8_t preference_ = 0;
  bool changed_ = false; ///< `apply` has something to do.
  std::uint32_t random_;
  std::uint32_t transaction_ = 0;
  std::uint32_t wait_ms_ = 0;
  std::uint32_t preferred_s_ = 0;
  std::uint32_t valid_s_ = 0;
  std::uint64_t began_ms_ = 0;
  std::uint64_t next_ms_ = 0;
  std::uint64_t renew_at_ms_ = never;
  std::uint64_t rebind_at_ms_ = never;
  std::uint64_t end_at_ms_ = never;
  reloco::optional<ipv6_address> offered_{};
  reloco::optional<ipv6_address> address_{};
  reloco::optional<ipv6_address> applied_{};
  reloco::array<ipv6_address, 2> dns_{};
  std::size_t server_size_ = 0;
  reloco::array<std::uint8_t, dhcpv6_max_server_id> server_{};
  reloco::array<std::uint8_t, dhcpv6_max_message_size> message_{};
};

/** @brief A UDP datagram that the client sends. */
using dhcpv6_datagram = reloco::array<std::uint8_t, udp_header_size + dhcpv6_max_message_size>;

/** @brief Does what is due for @p client on @p v6 at @p now, and writes the datagram to send from the link-local
 * address to `dhcpv6_servers`, if there is one, to @p out: its size, or 0. */
[[nodiscard]] inline result<std::size_t> dhcpv6_due_datagram(ipv6_interface &v6, dhcpv6_client &client,
                                                             std::uint64_t now, dhcpv6_datagram &out) noexcept {
  client.follow(v6);
  const auto from = v6.link_local();
  if (!from)
    return std::size_t{0};
  const auto message = client.poll(now);
  if (!message)
    return std::size_t{0};
  return build_udp(dhcpv6_client_port, dhcpv6_server_port, *message, *from, dhcpv6_servers, out.as_span());
}

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
