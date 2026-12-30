// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ethernet_device.hpp
 * @brief `structo::hw::ethernet_device<Mtu, ArpSlots, Ipv6>`: the Ethernet layer
 * of the network stack. Wraps a raw Ethernet NIC (a `net_device_ref` that
 * carries whole Ethernet frames) and presents it as a `net_device_ref` that
 * carries bare IP datagrams -- exactly what `slip_device`/`ppp_device`
 * present -- so `net::ipv4_node`, DHCP, UDP and TFTP run over Ethernet
 * unchanged. C++20 only.
 *
 * What it does:
 * - **TX**: picks the next hop (on-link destination, else the gateway), resolves
 *   its MAC through an `arp_table`, wraps the datagram in an Ethernet II frame.
 *   Limited and directed-broadcast destinations get the broadcast MAC, multicast
 *   ones `01:00:5e:...`. If the MAC is not known yet the datagram is parked in a
 *   single slot and an ARP request is sent; it goes out when the reply arrives, or
 *   is dropped after `pending_timeout_ms` (upper layers retransmit). A newer parked
 *   datagram replaces an older one.
 * - **RX**: drops frames not addressed to us (unicast MAC, broadcast, multicast),
 *   answers/learns ARP, and delivers IPv4 payloads (padding trimmed with the
 *   datagram's own length). Other ethertypes are dropped.
 * - **ARP housekeeping**: replies, announcements and request retries are emitted
 *   by `service()`, which must run periodically (`bootldr::netstack` does this from its timer task, through the
 *   device handle) and also runs after every received ARP frame.
 *
 * Addressing is pushed in with `configure()` (netstack does it when the static or
 * DHCP address changes). Unconfigured, only broadcast/multicast traffic can be
 * sent, which is all DHCP needs.
 *
 * With `Ipv6` it takes a `net::ipv6_port`, whose upkeep `service()` then does as well, and carries IPv6 datagrams,
 * too (`docs/ipv6.md`).
 *
 * Time comes from a millisecond callback or, like `ppp_device`, a
 * `clock_reader`/`atomic_clock_reader` (`clock_ref.hpp`).
 *
 * @code
 * // `my_eth_nic` is a polled Ethernet NIC driver (try_send/try_receive of whole frames, a MAC).
 * my_eth_nic raw_nic;
 * structo::hw::polled_net_device<my_eth_nic> raw_pnd{raw_nic};
 * structo::hw::net_device_ref raw{raw_pnd};             // frames in, frames out
 *
 * // `clock` is an already reset() structo::hw::clock_reader; ARP timeouts are measured with it.
 * // 1500 = largest IPv4 datagram carried; 8 = ARP cache slots.
 * structo::hw::ethernet_device<1500, 8> eth{raw, clock};
 * structo::hw::net_device_ref nic{eth};                 // IP datagrams in, IP datagrams out
 *
 * structo::bootldr::netstack<1500> net{sched, nic, cfg};
 * (void)net.start(); // through nic: polls raw_pnd every round, pushes the IP config and runs the ARP service
 * @endcode
 */

#include "../net/arp_table.hpp"
#include "../net/ethernet.hpp"
#include "../net/ipv4_config.hpp"
#include "../net/ipv6_interface.hpp"
#include "clock_ref.hpp"
#include "net_device_ref.hpp"

#include <reloco/cell.hpp>
#include <reloco/coroutine.hpp>
#include <reloco/lifetime.hpp>

#if RELOCO_HAS_COROUTINES

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace structo::hw {

template <std::size_t Mtu = 1500, std::size_t ArpSlots = 8, bool Ipv6 = false> class RELOCO_POINTER ethernet_device {
  static_assert(Mtu >= 68, "an IPv4 link must carry at least 68 bytes (RFC 791)");
  static_assert(!Ipv6 || Mtu >= net::ipv6_min_mtu, "an IPv6 link must carry at least 1280 bytes (RFC 8200)");

public:
  /** @brief How long a datagram waits for ARP resolution before it is dropped. */
  static constexpr std::uint64_t pending_timeout_ms = 3000;

  /**
   * @param raw NIC carrying Ethernet frames (must outlive this device).
   * @param clock Monotonic millisecond clock (borrowed).
   * @param mac Our MAC; all zero = ask `raw.mac_address()`, else a built-in locally administered one.
   */
  ethernet_device(net_device_ref raw RELOCO_LIFETIMEBOUND, ms_clock clock RELOCO_LIFETIMEBOUND,
                  const net_mac_address &mac = {}) noexcept
      : raw_(raw), clock_(clock), mac_(resolve_mac(raw, mac)), arp_(std::in_place, mac_, net::ipv4_address{}) {}

  /** @brief Same, with time from a `clock_reader`/`atomic_clock_reader` (already `reset()`). */
  template <
      typename Reader,
      std::enable_if_t<std::is_same_v<Reader, clock_reader> || std::is_same_v<Reader, atomic_clock_reader>, int> = 0>
  ethernet_device(net_device_ref raw RELOCO_LIFETIMEBOUND, Reader &reader RELOCO_LIFETIMEBOUND,
                  const net_mac_address &mac = {}) noexcept
      : ethernet_device(raw, ms_clock_of(reader), mac) {}

  /** @brief A device that speaks IPv6, too: @p v6 is what it knows of it, and our MAC address is that of @p v6. */
  template <typename Clock, bool On = Ipv6, std::enable_if_t<On, int> = 0>
  ethernet_device(net_device_ref raw RELOCO_LIFETIMEBOUND, Clock &&clock RELOCO_LIFETIMEBOUND,
                  const net::ipv6_port &v6 RELOCO_LIFETIMEBOUND) noexcept
      : ethernet_device(raw, clock, v6.borrow()->mac()) {
    v6_ = reloco::optional<const net::ipv6_port &>(v6);
  }

  ethernet_device(const ethernet_device &) = delete;
  ethernet_device &operator=(const ethernet_device &) = delete;

  [[nodiscard]] const net_mac_address &mac() const & noexcept RELOCO_LIFETIMEBOUND { return mac_; }

  [[nodiscard]] const net_mac_address &mac() const && = delete;

  /** @brief Pins `ip` -> `mac` in the ARP cache; `error::out_of_range` if it is full of static entries. */
  [[nodiscard]] result<void> add_static_arp(const net::ipv4_address &ip, const net_mac_address &mac) const noexcept {
    auto arp = arp_.borrow_mut();
    return arp->add_static(ip, mac);
  }

  /** @brief Applies address/netmask/gateway; a newly set address is announced with a gratuitous ARP. */
  void configure(const net::ipv4_config &cfg) const noexcept {
    auto arp = arp_.borrow_mut();
    const bool changed = cfg.address != arp->address();
    cfg_.set(cfg);
    arp->set_address(cfg.address);
    if (changed && cfg.configured())
      arp->announce();
  }

  [[nodiscard]] net::ipv4_config config() const noexcept { return cfg_.get(); }
  [[nodiscard]] bool has_pending() const noexcept { return pending_len_.get() != 0; }

  /** @brief What it was given to speak IPv6 with. */
  [[nodiscard]] reloco::optional<const net::ipv6_port &> ipv6() const noexcept { return v6_; }

  // --- net_device_traits backend interface (IP datagrams) ---
  // The stack's tasks share the device (a sender, the receiver and the timer's ARP upkeep at once), so it works
  // through `const` (Rust's `&self`): its buffers are lent per operation, and a borrowed one means busy.

  [[nodiscard]] std::size_t mtu() const noexcept { return Mtu; }
  [[nodiscard]] result<bool> link_up() const noexcept { return raw_.link_up(); }
  /** @brief The frame device beneath (polled through this layer's handle): what the device borrows. */
  [[nodiscard]] net_device_ref raw_device() const noexcept { return raw_; }

  /**
   * @brief Sends one IP datagram (parked until the next hop answers if needed). Fails with `error::invalid_argument`
   * if it has no plausible header, `error::out_of_range` if larger than `Mtu`, `error::busy` if another
   * send is in flight, `error::invalid_state` for an IPv4 unicast destination while unconfigured, and
   * `error::host_unreachable` for an IPv6 one without a router.
   */
  [[nodiscard]] reloco::local_task<void> send(span<const std::uint8_t> datagram) const noexcept {
    if (datagram.size() < 20 || ((datagram[0] >> 4) != 4 && !is_ipv6(datagram)))
      co_await reloco::unexpected(error::invalid_argument);
    if (datagram.size() > Mtu)
      co_await reloco::unexpected(error::out_of_range);
    auto tx = tx_.try_borrow_mut();
    if (!tx)
      co_await reloco::unexpected(error::busy);
    tx_state &t = **tx;

    const std::uint64_t now = clock_();
    auto mac = next_hop_mac(datagram, now);
    if (!mac) {
      if (mac.error() != error::try_again)
        co_await reloco::unexpected(mac.error());
      park(t, datagram, now); // a request is queued; flushed once the reply is learned
      (void)co_await service_links(now);
      co_return;
    }
    (void)co_await transmit(t, *mac, datagram);
  }

  /** @brief Awaits the next IP datagram addressed to us, copied into `dst` (ARP and neighbour discovery are handled on
   * the way). */
  [[nodiscard]] reloco::local_task<std::size_t> receive(span<std::uint8_t> dst) const noexcept {
    auto rx = rx_.try_borrow_mut();
    if (!rx)
      co_await reloco::unexpected(error::busy);
    span<std::uint8_t> frame = (*rx)->as_span();
    for (;;) {
      auto got = co_await raw_.receive(frame);
      std::size_t n = co_await std::move(got);
      auto f = net::parse_ethernet(span<const std::uint8_t>(frame).first(n));
      if (!f || !accepts(f->dst))
        continue;
      if (f->ethertype == net::arp_ethertype) {
        const std::uint64_t now = clock_();
        const bool known = [&]() noexcept {
          auto arp = arp_.borrow_mut();
          return arp->handle(f->payload, now);
        }();
        if (known)
          (void)co_await service_links(now);
        continue;
      }
      if constexpr (Ipv6) {
        if (f->ethertype == net::ipv6_ethertype && f->src != mac_ && f->payload.size() >= net::ipv6_header_size) {
          const std::size_t size =
              net::ipv6_header_size + ((static_cast<std::size_t>(f->payload[4]) << 8) | f->payload[5]);
          const auto pkt = net::parse_ipv6(f->payload);
          if (!pkt || size > dst.size())
            continue;
          const std::uint64_t now = clock_();
          if (v6_ && (*v6_).borrow_mut()->handle(*pkt, now)) {
            (void)co_await service_links(now);
            continue;
          }
          dst.first(size).copy_from(f->payload.first(size));
          co_return size;
        }
      }
      if (f->ethertype != net::ipv4_ethertype || f->payload.size() < 20)
        continue;
      std::size_t len = f->payload.size();
      const std::size_t total = (static_cast<std::size_t>(f->payload[2]) << 8) | f->payload[3];
      if (total >= 20 && total <= len)
        len = total; // trim Ethernet minimum-size padding
      if (len > dst.size())
        continue;
      dst.first(len).copy_from(f->payload.first(len));
      co_return len;
    }
  }

  /**
   * @brief Housekeeping: sends due ARP replies/announcements/requests, and those of neighbour discovery, and releases
   * or expires the parked datagram. Cheap when idle; call it periodically. NIC errors are not reported (ARP retries).
   */
  [[nodiscard]] reloco::local_task<void> service() const noexcept { (void)co_await service_links(clock_()); }

private:
  // What a send owns while it runs: the frame it builds, and the datagram parked until its next hop is known.
  struct tx_state {
    reloco::array<std::uint8_t, Mtu + net::ethernet_header_size> frame{};
    reloco::array<std::uint8_t, Mtu> pending{};
    std::uint64_t pending_since = 0;
  };

  static net_mac_address resolve_mac(net_device_ref raw, const net_mac_address &mac) noexcept {
    bool zero = true;
    for (auto b : mac)
      zero = zero && b == 0;
    if (!zero)
      return mac;
    if (auto m = raw.mac_address())
      return *m;
    return {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}; // locally administered
  }

  static bool is_ipv6(span<const std::uint8_t> d) noexcept {
    return Ipv6 && d.size() >= net::ipv6_header_size && (d[0] >> 4) == 6;
  }
  static std::uint16_t ethertype_of(span<const std::uint8_t> d) noexcept {
    return is_ipv6(d) ? net::ipv6_ethertype : net::ipv4_ethertype;
  }

  static net::ipv4_address ip_at(span<const std::uint8_t> d, std::size_t off) noexcept {
    return net::ipv4_address(d[off], d[off + 1], d[off + 2], d[off + 3]);
  }

  [[nodiscard]] bool accepts(const net_mac_address &dst) const noexcept {
    return dst == mac_ || net::is_group_mac(dst);
  }

  [[nodiscard]] static bool on_link(const net::ipv4_config &cfg, const net::ipv4_address &ip) noexcept {
    for (std::size_t i = 0; i < 4; ++i)
      if ((ip.octets[i] & cfg.netmask.octets[i]) != (cfg.address.octets[i] & cfg.netmask.octets[i]))
        return false;
    return true;
  }

  [[nodiscard]] static bool directed_broadcast(const net::ipv4_config &cfg, const net::ipv4_address &ip) noexcept {
    if (cfg.netmask.is_unspecified() || !on_link(cfg, ip))
      return false;
    for (std::size_t i = 0; i < 4; ++i)
      if ((ip.octets[i] | cfg.netmask.octets[i]) != 0xFF)
        return false;
    return true;
  }

  // The MAC for the next hop of a datagram, or `error::try_again` once a request is queued for it.
  [[nodiscard]] result<net_mac_address> next_hop_mac(span<const std::uint8_t> datagram,
                                                     std::uint64_t now) const noexcept {
    if constexpr (Ipv6) {
      if (is_ipv6(datagram)) {
        if (!v6_)
          return reloco::unexpected(error::unsupported_operation);
        net::ipv6_address to;
        to.octets.as_span().copy_from(datagram.subspan(24, 16));
        return (*v6_).borrow_mut()->next_hop_mac(to, now);
      }
    }
    const net::ipv4_address dst = ip_at(datagram, 16);
    const net::ipv4_config cfg = cfg_.get();
    if (dst.is_broadcast() || directed_broadcast(cfg, dst))
      return net::ethernet_broadcast_mac;
    if ((dst.octets[0] & 0xF0) == 0xE0)
      return net::ipv4_multicast_mac(dst);
    if (cfg.address.is_unspecified())
      return reloco::unexpected(error::invalid_state); // cannot ARP without a source address
    const bool direct = cfg.netmask.is_unspecified() || on_link(cfg, dst);
    auto arp = arp_.borrow_mut();
    return arp->lookup(direct || cfg.gateway.is_unspecified() ? dst : cfg.gateway, now);
  }

  void park(tx_state &t, span<const std::uint8_t> datagram, std::uint64_t now) const noexcept {
    t.pending.as_span().first(datagram.size()).copy_from(datagram);
    pending_len_.set(datagram.size());
    t.pending_since = now;
  }

  reloco::local_task<void> transmit(tx_state &t, net_mac_address mac,
                                    span<const std::uint8_t> datagram) const noexcept {
    std::size_t n = co_await net::build_ethernet(mac, mac_, ethertype_of(datagram), datagram, t.frame.as_span());
    auto sent = co_await raw_.send(span<const std::uint8_t>(t.frame.as_span()).first(n));
    co_await std::move(sent);
  }

  reloco::local_task<void> service_links(std::uint64_t now) const noexcept {
    // These frames use their own buffer, so this can run while a datagram send is parked on the NIC.
    // NIC errors are ignored: requests are retried, and a lost reply is re-requested by the peer.
    if (auto frame = arp_frame_.try_borrow_mut()) {
      span<std::uint8_t> out = (*frame)->as_span();
      for (unsigned i = 0; i < 4; ++i) {
        std::size_t n = 0;
        {
          auto arp = arp_.borrow_mut();
          auto tx = arp->poll(now);
          if (!tx)
            break;
          auto built = net::build_ethernet(tx->dst_mac, mac_, net::arp_ethertype, tx->payload, out);
          if (!built)
            break;
          n = *built;
        }
        (void)co_await raw_.send(span<const std::uint8_t>(out).first(n));
      }
      if constexpr (Ipv6) {
        for (unsigned i = 0; v6_ && i < 4; ++i) {
          const auto n = (*v6_).borrow_mut()->poll(now, out);
          if (!n)
            break;
          (void)co_await raw_.send(span<const std::uint8_t>(out).first(*n));
        }
      }
    }

    const std::size_t len = pending_len_.get();
    if (len == 0)
      co_return;
    auto tx = tx_.try_borrow_mut();
    if (!tx)
      co_return; // a send in flight flushes it later
    tx_state &t = **tx;
    if (now - t.pending_since >= pending_timeout_ms) {
      pending_len_.set(0);
      co_return;
    }
    const span<const std::uint8_t> datagram = span<const std::uint8_t>(t.pending.as_span()).first(len);
    const auto mac = next_hop_mac(datagram, now);
    if (!mac)
      co_return;
    pending_len_.set(0);
    std::size_t n = co_await net::build_ethernet(*mac, mac_, ethertype_of(datagram), datagram, t.frame.as_span());
    auto sent = co_await raw_.send(span<const std::uint8_t>(t.frame.as_span()).first(n));
    (void)sent;
  }

  net_device_ref raw_;
  ms_clock clock_;
  net_mac_address mac_;
  reloco::cell<net::ipv4_config> cfg_{};
  reloco::ref_cell<net::arp_table<ArpSlots>> arp_;
  reloco::ref_cell<reloco::array<std::uint8_t, Mtu + net::ethernet_header_size>> rx_{};
  reloco::ref_cell<tx_state> tx_{};
  static constexpr std::size_t upkeep_frame_size =
      Ipv6 ? net::ipv6_interface::frame_size : net::ethernet_header_size + net::arp_packet_size;
  reloco::ref_cell<reloco::array<std::uint8_t, upkeep_frame_size>> arp_frame_{};
  reloco::cell<std::size_t> pending_len_{0};
  reloco::optional<const net::ipv6_port &> v6_{};
};

template <std::size_t Mtu, std::size_t ArpSlots, bool Ipv6>
struct net_device_traits<ethernet_device<Mtu, ArpSlots, Ipv6>> {
  using device = ethernet_device<Mtu, ArpSlots, Ipv6>;
  static std::size_t mtu(const device &d) noexcept { return d.mtu(); }
  static result<bool> link_up(device &d) noexcept { return d.link_up(); }
  static result<net_mac_address> mac_address(device &d) noexcept { return d.mac(); }
  // The stack reaches the frame device beneath through this one: polling it, and the ARP upkeep.
  static void poll(device &d) noexcept { d.raw_device().poll(); }
  static void configure_ipv4(device &d, const net::ipv4_config &c) noexcept {
    const net::ipv4_config cur = d.config();
    if (cur.address != c.address || cur.netmask != c.netmask || cur.gateway != c.gateway)
      d.configure(c);
  }
  static const net::ipv6_port *ipv6(device &d) noexcept {
    const auto v6 = d.ipv6();
    return v6 ? &*v6 : nullptr;
  }
  RELOCO_CORO_WRAPPER static local_task<void> service(device &d RELOCO_LIFETIMEBOUND) noexcept { return d.service(); }
  RELOCO_CORO_WRAPPER static local_task<std::size_t> receive(device &d RELOCO_LIFETIMEBOUND,
                                                             span<std::uint8_t> dst RELOCO_LIFETIMEBOUND) noexcept {
    return d.receive(dst);
  }
  RELOCO_CORO_WRAPPER static local_task<void> send(device &d RELOCO_LIFETIMEBOUND,
                                                   span<const std::uint8_t> frame RELOCO_LIFETIMEBOUND) noexcept {
    return d.send(frame);
  }
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
