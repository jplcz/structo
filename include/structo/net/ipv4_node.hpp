// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ipv4_node.hpp
 * @brief `structo::net::ipv4_node<Mtu>`: a minimal coroutine IPv4 endpoint
 * over a `hw::net_device_ref` (SLIP today; PPP later, since the device
 * carries bare IP datagrams). C++20 only.
 *
 * `receive(buf)` awaits the next datagram addressed to this node. Echo requests
 * (ping) are answered internally; malformed packets, fragments, packets for
 * other hosts and other ICMP types are dropped silently. `send()` builds and
 * transmits a datagram. Both are `reloco::local_task`s, so they suspend while the
 * device has nothing to deliver / no room to send and are resumed by whoever
 * drives the device (`polled_net_device::poll()` or an IRQ handler).
 *
 * The node is shared (its operations take `const`, as Rust's `&self` with cells
 * inside), so a receiving task and any number of senders reach it at once. It
 * owns one TX buffer of `Mtu` bytes (so the largest payload is `Mtu - 20`); a
 * datagram is received into the caller's buffer, which its `payload` views.
 * Only one `receive()` and one `send()` (or echo reply) may be in flight at a
 * time; a second one fails with `error::busy`.
 *
 * ## Addressing
 *
 * The node starts either with a static address (constructor) or
 * unconfigured. While unconfigured (0.0.0.0) it accepts datagrams for any
 * destination and sends with source 0.0.0.0, which is what DHCP needs.
 * `configure()` applies a static or DHCP-learned `ipv4_config` at any time
 * (see `dhcp_client.hpp`); `configure({})` returns to the unconfigured state.
 *
 * ## IPv6
 *
 * `receive_ip()` and `send_from()` are the same for both families, on a device that speaks IPv6 (an `ethernet_device`
 * with an `ipv6_port`, which has the addresses). Programs that do not call them pay nothing for it.
 *
 * @code
 * structo::hw::slip_device<1006> slip{uart};
 * structo::hw::polled_net_device<decltype(slip)> pnd{slip};
 * structo::hw::net_device_ref nic{pnd};
 * structo::net::ipv4_node<1006> ip{nic, {192, 168, 7, 2}}; // our address
 *
 * reloco::local_task<void> app(const structo::net::ipv4_node<1006> &ip) {
 *   reloco::array<std::uint8_t, 1006> buf{};
 *   for (;;) {
 *     // Inner co_await suspends until a datagram for us arrives (pings are
 *     // answered meanwhile); outer one unwraps the result or ends the task on error.
 *     auto pkt = co_await co_await ip.receive(buf);
 *     if (pkt.header.protocol == structo::net::ip_proto_udp) {
 *       // Send the same payload back to the sender.
 *       co_await co_await ip.send(structo::net::ip_proto_udp, pkt.header.src, pkt.payload);
 *     }
 *   }
 * }
 * @endcode
 */

#include "icmp.hpp"
#include "icmpv6.hpp"
#include "ip_address.hpp"
#include "ipv4_config.hpp"
#include "ipv6_interface.hpp"

#if RELOCO_HAS_COROUTINES

#include "../hw/net_device_ref.hpp"

#include <reloco/cell.hpp>
#include <reloco/lifetime.hpp>

#include <utility>

namespace structo::net {

template <std::size_t Mtu = 1006> class RELOCO_POINTER ipv4_node {
public:
  /** @brief Node with a static address (no netmask/gateway). */
  ipv4_node(hw::net_device_ref dev RELOCO_LIFETIMEBOUND, ipv4_address local) noexcept
      : dev_(dev), cfg_(ipv4_config::make_static(local)) {}
  /** @brief Node with a full static configuration, or unconfigured if `cfg` has no address. */
  explicit ipv4_node(hw::net_device_ref dev RELOCO_LIFETIMEBOUND, const ipv4_config &cfg = {}) noexcept
      : dev_(dev), cfg_(cfg) {}
  ipv4_node(const ipv4_node &) = delete;
  ipv4_node &operator=(const ipv4_node &) = delete;

  [[nodiscard]] ipv4_address address() const noexcept { return cfg_.get().address; }
  [[nodiscard]] ipv4_config config() const noexcept { return cfg_.get(); }
  [[nodiscard]] bool configured() const noexcept { return cfg_.get().configured(); }

  /** @brief Applies a static or DHCP-learned configuration (`{}` to unconfigure). */
  void configure(const ipv4_config &cfg) const noexcept { cfg_.set(cfg); }

  /** @brief Awaits the next valid datagram for this node into @p buf, which its payload views (see file docs for
   * what is consumed). */
  [[nodiscard]] reloco::local_task<ipv4_packet> receive(span<std::uint8_t> buf RELOCO_LIFETIMEBOUND) const noexcept {
    if (rx_busy_.get())
      co_await reloco::unexpected(error::busy);
    const flag_guard guard{rx_busy_};
    for (;;) {
      auto frame = co_await dev_.receive(buf);
      std::size_t n = co_await std::move(frame);
      auto pkt = parse_ipv4(span<const std::uint8_t>(buf).first(n));
      if (!pkt)
        continue;
      const auto &h = pkt->header;
      if (configured() && h.dst != address() && !h.dst.is_broadcast())
        continue;
      if (h.protocol == ip_proto_icmp) {
        auto echo = parse_icmp_echo(pkt->payload);
        if (configured() && echo && echo->type == icmp_echo_request) {
          auto sent = co_await reply_echo(h.src, *echo);
          (void)sent; // a failed reply (e.g. tx busy) is just a lost ping
        }
        continue;
      }
      co_return *pkt;
    }
  }

  /** @brief `receive` for both families: IPv6 packets for an address or group of the device come, too, but for echo
   * requests, which are answered. */
  [[nodiscard]] reloco::local_task<ip_packet> receive_ip(span<std::uint8_t> buf RELOCO_LIFETIMEBOUND) const noexcept {
    if (rx_busy_.get())
      co_await reloco::unexpected(error::busy);
    const flag_guard guard{rx_busy_};
    for (;;) {
      auto frame = co_await dev_.receive(buf);
      const span<const std::uint8_t> got = span<const std::uint8_t>(buf).first(co_await std::move(frame));
      if (!got.empty() && (got[0] >> 4) == 6) {
        const auto v6 = dev_.ipv6();
        const auto pkt = parse_ipv6(got);
        if (!v6 || !pkt || !v6->borrow()->accepts(pkt->header.dst))
          continue;
        if (pkt->header.protocol == ip_proto_icmpv6) {
          const auto m = parse_icmpv6(pkt->payload, pkt->header.src, pkt->header.dst);
          if (!m)
            continue;
          if (m->type == icmpv6_type::echo_request) {
            (void)co_await reply_echo(pkt->header, *m); // a failed reply is just a lost ping
            continue;
          }
        }
        co_return ip_packet(*pkt);
      }
      const auto pkt = parse_ipv4(got);
      if (!pkt || (configured() && pkt->header.dst != address() && !pkt->header.dst.is_broadcast()))
        continue;
      if (pkt->header.protocol == ip_proto_icmp) {
        const auto echo = parse_icmp_echo(pkt->payload);
        if (configured() && echo && echo->type == icmp_echo_request)
          (void)co_await reply_echo(pkt->header.src, *echo);
        continue;
      }
      co_return ip_packet(*pkt);
    }
  }

  /** @brief The address of ours to talk to @p dst from; unspecified if there is none. */
  [[nodiscard]] ip_address source_for(const ip_address &dst) const noexcept {
    const auto to = dst.ipv6();
    if (!to)
      return address();
    const auto v6 = dev_.ipv6();
    return v6 ? v6->borrow()->source_for(*to).value_or(ipv6_address{}) : ipv6_address{};
  }

  /** @brief Builds and sends one datagram of either family, as `send`, but from an address that is given: checksums
   * in @p payload cover it. `error::invalid_state` without an IPv6 address: see `source_for`. */
  [[nodiscard]] reloco::local_task<void> send_from(std::uint8_t protocol, ip_address src, ip_address dst,
                                                   span<const std::uint8_t> payload) const noexcept {
    auto tx = tx_.try_borrow_mut();
    if (!tx)
      co_await reloco::unexpected(error::busy);
    const span<std::uint8_t> out = (**tx).as_span();
    std::size_t n = 0;
    if (const auto from = src.ipv6(), to = dst.ipv6(); from && to) {
      if (from->is_unspecified()) // nobody could answer
        co_await reloco::unexpected(error::invalid_state);
      ipv6_header h;
      h.protocol = protocol;
      h.hop_limit = hop_limit();
      h.src = *from;
      h.dst = *to;
      n = co_await build_ipv6(h, payload, out);
    } else if (const auto from4 = src.ipv4(), to4 = dst.ipv4(); from4 && to4) {
      ipv4_header h;
      h.protocol = protocol;
      h.src = *from4;
      h.dst = *to4;
      h.identification = take_id();
      n = co_await build_ipv4(h, payload, out);
    } else {
      co_await reloco::unexpected(error::invalid_argument);
    }
    co_await co_await dev_.send(span<const std::uint8_t>(out).first(n));
  }

  /** @brief Builds and sends one datagram to `dst`; completes once the device accepted it. */
  [[nodiscard]] reloco::local_task<void> send(std::uint8_t protocol, ipv4_address dst,
                                              span<const std::uint8_t> payload) const noexcept {
    // The TX buffer is lent to one send at a time: a second one finds it borrowed (Rust: `RefCell::try_borrow_mut`).
    auto tx = tx_.try_borrow_mut();
    if (!tx)
      co_await reloco::unexpected(error::busy);
    reloco::array<std::uint8_t, Mtu> &out = **tx;
    ipv4_header h;
    h.protocol = protocol;
    h.src = address();
    h.dst = dst;
    h.identification = take_id();
    std::size_t n = co_await build_ipv4(h, payload, out.as_span());
    auto sent = co_await dev_.send(reloco::span<const std::uint8_t>(out.as_span()).first(n));
    co_await std::move(sent);
  }

  /** @brief The device the node runs on: the one handle through which the stack also polls and services it. */
  [[nodiscard]] hw::net_device_ref device() const noexcept { return dev_; } // what the handle borrows, not the node

  /** @brief What the device knows of IPv6 on its link; empty if it does not speak it. */
  [[nodiscard]] reloco::optional<const ipv6_port &> ipv6() const noexcept RELOCO_LIFETIMEBOUND { return dev_.ipv6(); }

private:
  // Clears the in-flight flag on every exit path, including destruction of a parked coroutine.
  struct RELOCO_POINTER flag_guard {
    const reloco::cell<bool> &f;
    explicit flag_guard(const reloco::cell<bool> &flag RELOCO_LIFETIMEBOUND) noexcept : f(flag) { f.set(true); }
    ~flag_guard() { f.set(false); }
    flag_guard(const flag_guard &) = delete;
    flag_guard &operator=(const flag_guard &) = delete;
    flag_guard(flag_guard &&) = delete;
    flag_guard &operator=(flag_guard &&) = delete;
  };

  [[nodiscard]] std::uint16_t take_id() const noexcept {
    const std::uint16_t id = next_id_.get();
    next_id_.set(static_cast<std::uint16_t>(id + 1));
    return id;
  }

  // The echo data views the caller's receive buffer while the reply is built into tx_, so they never overlap.
  reloco::local_task<void> reply_echo(ipv4_address to, icmp_echo req) const noexcept {
    auto tx = tx_.try_borrow_mut();
    if (!tx)
      co_await reloco::unexpected(error::busy);
    reloco::array<std::uint8_t, Mtu> &out = **tx;
    reloco::array<std::uint8_t, Mtu> icmp{};
    std::size_t m = co_await build_icmp_echo(icmp_echo_reply, req.id, req.seq, req.data, icmp.as_span());
    ipv4_header h;
    h.protocol = ip_proto_icmp;
    h.src = address();
    h.dst = to;
    h.identification = take_id();
    std::size_t n = co_await build_ipv4(h, reloco::span<const std::uint8_t>(icmp.as_span()).first(m), out.as_span());
    auto sent = co_await dev_.send(reloco::span<const std::uint8_t>(out.as_span()).first(n));
    co_await std::move(sent);
  }

  [[nodiscard]] std::uint8_t hop_limit() const noexcept {
    const auto v6 = dev_.ipv6();
    return v6 ? v6->borrow()->hop_limit() : std::uint8_t{64};
  }

  // Put together in tx_: the data first, then the headers in front of it.
  reloco::local_task<void> reply_echo(ipv6_header request, icmpv6_message m) const noexcept {
    const ip_address from = request.dst.is_multicast() ? source_for(request.src) : ip_address(request.dst);
    auto tx = tx_.try_borrow_mut();
    if (!tx)
      co_await reloco::unexpected(error::busy);
    const span<std::uint8_t> out = (**tx).as_span();
    constexpr std::size_t data_at = ipv6_header_size + icmpv6_header_size;
    if (from.is_unspecified() || request.src.is_multicast() || request.src.is_unspecified() ||
        out.size() < data_at + m.body.size())
      co_await reloco::unexpected(error::invalid_argument);
    ipv6_header h;
    h.protocol = ip_proto_icmpv6;
    h.hop_limit = hop_limit();
    h.src = from.ipv6().value_or(ipv6_address{});
    h.dst = request.src;
    out.subspan(data_at, m.body.size()).copy_from(m.body);
    const std::size_t size = co_await build_icmpv6(icmpv6_type::echo_reply, 0, m.rest, m.body.size(), h.src, h.dst,
                                                   out.subspan(ipv6_header_size));
    const std::size_t n = co_await build_ipv6_header(h, size, out);
    co_await co_await dev_.send(span<const std::uint8_t>(out).first(n));
  }

  hw::net_device_ref dev_;
  reloco::cell<ipv4_config> cfg_;
  reloco::ref_cell<reloco::array<std::uint8_t, Mtu>> tx_{};
  reloco::cell<std::uint16_t> next_id_{1};
  reloco::cell<bool> rx_busy_{false};
};

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
