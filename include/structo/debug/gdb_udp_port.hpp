// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gdb_udp_port.hpp
 * @brief `structo::debug::gdb_udp_port`: GDB over the network (`target remote udp:10.0.0.2:3333`) while the kernel
 * stands still. It works a network controller by polling, with just enough ARP, IPv4 and UDP to be found and to answer,
 * and uses nothing of the kernel's own network stack. C++20 only.
 *
 * @p Driver is what `hw::ethernet_nic` takes: `read_mac`, `tx_submit`, `rx_peek`, `rx_release`. A target of `gdb_stub`
 * passes on to `get`, `put` and `flush`, and says `static constexpr bool reliable = false`.
 *
 * It is simplest to give the debugger a controller of its own. If the kernel uses it as well, the kernel's receive path
 * passes every frame to `accept` first, so that `gdb_stub::poll` sees what GDB sends; and the driver must be usable
 * from an exception that interrupted it at any point.
 *
 * > Anybody who can send packets to the port controls the machine. For development networks only.
 */

#include "../net/arp.hpp"
#include "../net/ethernet.hpp"
#include "../net/udp.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::debug {

template <typename Driver> class RELOCO_POINTER gdb_udp_port {
public:
  gdb_udp_port(Driver &driver RELOCO_LIFETIMEBOUND, const net::ipv4_address &address,
               std::uint16_t port = 3333) noexcept
      : driver_(driver), mac_(driver.read_mac()), address_(address), port_(port) {}

  [[nodiscard]] reloco::optional<std::uint8_t> get() noexcept {
    if (rx_.at == rx_.size)
      receive();
    return rx_.at != rx_.size ? reloco::optional<std::uint8_t>(rx_.data[rx_.at++]) : reloco::nullopt;
  }
  void put(std::uint8_t c) noexcept {
    tx_[tx_size_++] = c;
    if (tx_size_ == tx_.size())
      flush();
  }
  /** @brief Sends what was put to where GDB last wrote from. */
  void flush() noexcept {
    if (tx_size_ != 0 && gdb_.port != 0) {
      const auto udp = net::build_udp(port_, gdb_.port, tx_.as_span().first(tx_size_), address_, gdb_.ip, a_.as_span());
      net::ipv4_header h;
      h.protocol = net::ip_proto_udp;
      h.src = address_;
      h.dst = gdb_.ip;
      if (udp)
        if (const auto ip = net::build_ipv4(h, a_.as_span().first(*udp), b_.as_span()))
          transmit(gdb_.mac, net::ipv4_ethertype, *ip);
    }
    tx_size_ = 0;
  }

  /** @brief Takes a frame that has been received if it is for the debugger: false for any other. */
  bool accept(reloco::span<const std::uint8_t> frame) noexcept {
    const kind k = look(frame, mac_, address_, port_, rx_, gdb_, asking_);
    if (k == kind::question)
      answer();
    return k != kind::other;
  }

private:
  static constexpr std::size_t piece = 512; ///< Of a longer packet: to GDB, all this is one stream.
  enum class kind : std::uint8_t { other, data, question };
  struct peer {
    hw::net_mac_address mac{};
    net::ipv4_address ip{};
    std::uint16_t port = 0;
  };
  struct received {
    reloco::array<std::uint8_t, 1472> data{};
    std::size_t at = 0;
    std::size_t size = 0;
  };

  /** What @p frame is: notes who asked, or keeps the data. */
  [[nodiscard]] static kind look(reloco::span<const std::uint8_t> frame, const hw::net_mac_address &mac,
                                 const net::ipv4_address &address, std::uint16_t port, received &rx, peer &gdb,
                                 peer &asking) noexcept {
    const auto f = net::parse_ethernet(frame);
    if (!f || (f->dst != mac && f->dst != net::ethernet_broadcast_mac))
      return kind::other;
    if (f->ethertype == net::arp_ethertype) {
      const auto q = net::parse_arp(f->payload);
      if (!q || q->op != net::arp_request || q->target_ip != address)
        return kind::other;
      asking = {q->sender_mac, q->sender_ip, 0};
      return kind::question;
    }
    if (f->ethertype != net::ipv4_ethertype)
      return kind::other;
    const auto p = net::parse_ipv4(f->payload);
    if (!p || p->header.protocol != net::ip_proto_udp || p->header.dst != address)
      return kind::other;
    const auto d = net::parse_udp(p->payload, p->header.src, p->header.dst);
    if (!d || d->dst_port != port)
      return kind::other;
    if (rx.at != rx.size || d->payload.size() > rx.data.size())
      return kind::data; // GDB says it again
    gdb = {f->src, p->header.src, d->src_port};
    rx.data.as_span().first(d->payload.size()).copy_from(d->payload);
    rx.at = 0;
    rx.size = d->payload.size();
    return kind::data;
  }
  void receive() noexcept {
    while (rx_.at == rx_.size) {
      kind k = kind::other;
      {
        const auto frame = driver_.rx_peek();
        if (!frame)
          return;
        k = look(*frame, mac_, address_, port_, rx_, gdb_, asking_);
      }
      driver_.rx_release();
      if (k == kind::question)
        answer();
    }
  }
  /** Tells who asked for the address that it is here. */
  void answer() noexcept {
    net::arp_packet a;
    a.op = net::arp_reply;
    a.sender_mac = mac_;
    a.sender_ip = address_;
    a.target_mac = asking_.mac;
    a.target_ip = asking_.ip;
    if (const auto n = net::build_arp(a, b_.as_span()))
      transmit(asking_.mac, net::arp_ethertype, *n);
  }
  /** Sends the @p size bytes in b_. */
  void transmit(hw::net_mac_address to, std::uint16_t type, std::size_t size) noexcept {
    a_ = {}; // the padding of a short frame
    const auto n = net::build_ethernet(to, mac_, type, b_.as_span().first(size), a_.as_span());
    if (!n)
      return;
    const auto frame = a_.as_span().first(*n < 60 ? 60 : *n);
    for (int tries = 0; tries < 100'000; ++tries) {
      const auto sent = driver_.tx_submit(frame);
      if (sent || sent.error() != reloco::error::try_again)
        return;
    }
  }

  Driver &driver_;
  hw::net_mac_address mac_;
  net::ipv4_address address_;
  std::uint16_t port_;
  peer gdb_{};
  peer asking_{};
  std::size_t tx_size_ = 0;
  received rx_{};
  reloco::array<std::uint8_t, piece> tx_{};
  reloco::array<std::uint8_t, piece + 64> a_{};
  reloco::array<std::uint8_t, piece + 64> b_{};
};

} // namespace structo::debug

#endif // RELOCO_HAS_COROUTINES
