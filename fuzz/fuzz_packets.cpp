// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The network: every parser on the bytes as they are, and the protocols' state machines on a conversation.
//
// Input: one byte that picks what is spoken to. For a parser, the packet follows. For a conversation, messages follow,
// each with one byte for how much time has passed and one for its size; their checksums and transaction numbers are
// made right, which nothing gets past otherwise.
// Checks beyond "no crash": payloads lie in the packet; what a TCP connection takes in is what fits its buffer.

#include "fuzz_common.hpp"

#include <structo/hw/ppp_framing.hpp>
#include <structo/hw/slip_device.hpp>
#include <structo/net/arp_table.hpp>
#include <structo/net/dhcp_client.hpp>
#include <structo/net/dhcpv6_client.hpp>
#include <structo/net/ethernet.hpp>
#include <structo/net/icmp.hpp>
#include <structo/net/icmpv6.hpp>
#include <structo/net/ipv4.hpp>
#include <structo/net/ipv6.hpp>
#include <structo/net/ipv6_interface.hpp>
#include <structo/net/ppp.hpp>
#include <structo/net/tcp.hpp>
#include <structo/net/tcp_connection.hpp>
#include <structo/net/tftp.hpp>
#include <structo/net/udp.hpp>

#include <vector>

namespace {

using namespace structo;
using namespace structo::net;
using reloco::span;
using structo_fuzz::check;
using octets = std::vector<std::uint8_t>;

constexpr hw::net_mac_address our_mac{2, 0, 0, 0, 0, 9};
constexpr ipv4_address us4{10, 0, 0, 2};
constexpr ipv4_address them4{10, 0, 0, 1};
constexpr ipv6_address them6{0xFE80, 0, 0, 0, 0, 0, 0, 1};
constexpr ipv6_address everybody{0xFF02, 0, 0, 0, 0, 0, 0, 1};

void parse_all(span<const std::uint8_t> d) {
  if (const auto e = parse_ethernet(d))
    structo_fuzz::touch(e->payload);
  (void)parse_arp(d);
  if (const auto p = parse_ipv4(d)) {
    check(p->payload.size() <= d.size(), "a payload lies in its packet");
    structo_fuzz::touch(p->payload);
    (void)parse_tcp(p->payload, p->header.src, p->header.dst);
    (void)parse_udp(p->payload, p->header.src, p->header.dst);
  }
  if (const auto p = parse_ipv6(d)) {
    check(p->payload.size() <= d.size(), "a payload lies in its packet");
    structo_fuzz::touch(p->payload);
    (void)parse_icmpv6(p->payload, p->header.src, p->header.dst);
  }
  if (const auto i = parse_icmp_echo(d))
    structo_fuzz::touch(i->data);
  (void)parse_dhcp(d);
  if (const auto t = parse_tftp(d)) {
    structo_fuzz::touch(t->data);
    structo_fuzz::touch(t->message);
  }
  nd_options options(d);
  const bool valid = options.valid();
  std::size_t n = 0;
  while (const auto o = options.next()) {
    check(++n <= d.size() / 8, "every option takes some of the message");
    structo_fuzz::touch(o->bytes);
  }
  (void)valid;
}

/** The messages of a conversation. */
template <typename F> void each_message(structo_fuzz::input &in, F &&f) {
  std::uint64_t now = 1000;
  for (int i = 0; i < 64 && !in.empty(); ++i) {
    const std::uint8_t wait = in.byte();
    now += (std::uint64_t{wait & 15U} << (wait >> 4U)) * 4;
    const auto part = structo_fuzz::octets(in.sized());
    f(octets(part.begin(), part.end()), now);
  }
}

void talk_dhcp(structo_fuzz::input &in) {
  dhcp_client client(our_mac, 0x1234'5678);
  octets xid(4);
  each_message(in, [&](octets m, std::uint64_t now) {
    if (const auto out = client.poll(now); out && out->size() >= 8)
      xid.assign(out->begin() + 4, out->begin() + 8);
    if (m.size() < 2)
      return;
    // Answers begin with the header, of which the input only has the address; the options follow.
    octets reply(dhcp_fixed_size);
    reply.at(0) = 2;
    reply.at(1) = 1;
    reply.at(2) = 6;
    for (std::size_t i = 0; i < 4; ++i)
      reply.at(4 + i) = xid.at(i);
    reply.at(16) = 10;
    reply.at(19) = m.at(0);
    for (std::size_t i = 0; i < 6; ++i)
      reply.at(28 + i) = our_mac[i];
    reply.insert(reply.end(), {0x63, 0x82, 0x53, 0x63});
    reply.insert(reply.end(), m.begin() + 1, m.end());
    octets udp(udp_header_size + reply.size());
    if (!build_udp(dhcp_server_port, dhcp_client_port, reply, them4, us4, udp))
      return;
    ip_packet p;
    p.protocol = ip_proto_udp;
    p.src = them4;
    p.dst = us4;
    p.payload = udp;
    check(client.on_packet(p, now), "an answer is taken");
    (void)client.config();
  });
}

void talk_ipv6(structo_fuzz::input &in) {
  reloco::array<ipv6_neighbor, 4> neighbors{};
  ipv6_interface v6(our_mac, neighbors);
  dhcpv6_client dhcp(our_mac, 0x1234'5678);
  dhcp.start();
  octets frame(ipv6_interface::frame_size), id(3);
  each_message(in, [&](octets m, std::uint64_t now) {
    for (int i = 0; i < 16 && v6.poll(now, frame); ++i) {
    }
    if (const auto out = dhcp.poll(now); out && out->size() >= 4)
      id.assign(out->begin() + 1, out->begin() + 4);
    if (m.size() < 6)
      return;
    ipv6_header h;
    h.src = them6;
    h.dst = everybody;
    h.hop_limit = 255;
    if ((m.at(0) & 0x80U) != 0) { // of ICMPv6: its type, code and four bytes, then the body
      octets packet(icmpv6_header_size + m.size() - 6);
      const span<const std::uint8_t> body = span<const std::uint8_t>(m).subspan(6);
      span<std::uint8_t>(packet).subspan(icmpv6_header_size).copy_from(body);
      const std::uint32_t rest =
          (std::uint32_t{m.at(2)} << 24U) | (std::uint32_t{m.at(3)} << 16U) | (std::uint32_t{m.at(4)} << 8U) | m.at(5);
      if (!build_icmpv6(m.at(0), m.at(1), rest, body.size(), h.src, h.dst, packet))
        return;
      if (m.at(0) == icmpv6_type::listener_query)
        h.hop_limit = 1;
      h.protocol = ip_proto_icmpv6;
      (void)v6.handle(ipv6_packet{h, packet}, now);
    } else {
      for (std::size_t i = 0; i < 3; ++i)
        m.at(1 + i) = id.at(i);
      octets udp(udp_header_size + m.size());
      if (!build_udp(dhcpv6_server_port, dhcpv6_client_port, m, h.src, h.dst, udp))
        return;
      h.protocol = ip_proto_udp;
      check(dhcp.on_packet(ipv6_packet{h, udp}, now), "an answer is taken");
      dhcp.apply(v6);
      dhcp.follow(v6);
    }
    (void)v6.source_for(them6);
    (void)v6.next_hop_mac(ipv6_address{0x2001, 0xDB8, 0, 0, 0, 0, 0, 7}, now);
  });
}

void talk_tcp(structo_fuzz::input &in, bool active) {
  reloco::array<std::uint8_t, 300> rx{};
  reloco::array<std::uint8_t, 200> tx{};
  basic_tcp_connection<> c(rx.as_span(), tx.as_span());
  tcp_endpoints at;
  at.local = us4;
  at.remote = them4;
  at.local_port = 80;
  at.remote_port = 4000;
  constexpr std::uint32_t iss = 0xFFFF'FF00; // the numbers wrap around
  std::uint32_t theirs = 5000, ours = iss + 1;
  if (active) {
    c.connect(at, iss, 0);
  } else {
    tcp_segment syn;
    syn.seq = theirs - 1;
    syn.flags = tcp_flag::syn;
    syn.window = 1000;
    c.accept(at, syn, iss, 0);
  }
  reloco::array<std::uint8_t, 700> out{};
  each_message(in, [&](octets m, std::uint64_t now) {
    if (m.size() >= 5) {
      // How far the numbers are from the ones expected, the flags, and the window; the rest is data.
      tcp_segment s;
      s.src_port = at.remote_port;
      s.dst_port = at.local_port;
      s.seq = theirs + static_cast<std::uint32_t>(static_cast<std::int8_t>(m.at(0)));
      s.ack = ours + static_cast<std::uint32_t>(static_cast<std::int8_t>(m.at(1)));
      s.flags = m.at(2);
      s.window = static_cast<std::uint16_t>(m.at(3) << (m.at(4) & 7U));
      if ((m.at(4) & 8U) != 0)
        s.window_scale = static_cast<std::uint8_t>(m.at(4) >> 4U);
      s.payload = span<const std::uint8_t>(m).subspan(5);
      c.receive(s, now);
      if ((m.at(4) & 0x80U) != 0)
        c.path_mtu(m.at(3) * 8U, ours, now);
      theirs += static_cast<std::uint32_t>(s.payload.size());
    } else if (m.size() == 4) {
      const auto n = c.write(span<const std::uint8_t>(m));
      check(n <= m.size(), "no more is written than was given");
    } else if (m.size() == 3) {
      reloco::array<std::uint8_t, 100> some{};
      check(c.read(some) <= some.size(), "no more is read than fits");
    } else if (m.size() == 2) {
      c.finish();
    } else if (m.size() == 1) {
      c.release(now);
    }
    check(c.readable() <= rx.size(), "what waits to be read fits its buffer");
    check(c.writable() <= tx.size(), "there is no more room than the buffer has");
    for (int i = 0; i < 100; ++i) {
      const std::size_t n = c.emit(now, out);
      check(n <= out.size(), "a segment fits its buffer");
      if (n == 0)
        break;
      const auto sent = parse_tcp(span<const std::uint8_t>(out).first(n), us4, them4);
      check(sent.has_value(), "what is sent is a segment");
      ours = sent->seq + sent->length();
    }
    (void)c.deadline();
  });
}

void talk_ppp(structo_fuzz::input &in) {
  ppp_link link;
  link.open();
  each_message(in, [&](octets m, std::uint64_t now) {
    for (int i = 0; i < 16; ++i)
      if (const auto out = link.next_packet(now))
        structo_fuzz::touch(out->data);
      else
        break;
    if (m.empty())
      return;
    const std::uint16_t protocol = (m.at(0) & 1U) != 0 ? hw::ppp_proto_ipcp : hw::ppp_proto_lcp;
    (void)link.on_frame(protocol, span<const std::uint8_t>(m).subspan(1), now);
    (void)link.ipv4();
  });
}

void decode_streams(span<const std::uint8_t> d) {
  reloco::array<std::uint8_t, 100> room{};
  hw::ppp_decoder ppp(room);
  for (const std::uint8_t b : d)
    if (ppp.push(b))
      structo_fuzz::touch(ppp.frame().payload);
  hw::slip_decoder slip(room);
  for (const std::uint8_t b : d)
    if (slip.push(b)) {
      const auto f = slip.frame();
      check(f.size() <= room.size(), "a frame fits its buffer");
      structo_fuzz::touch(f);
    }
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  switch (in.byte() & 7U) {
  case 0:
    parse_all(structo_fuzz::octets(in.rest()));
    break;
  case 1:
    talk_dhcp(in);
    break;
  case 2:
    talk_ipv6(in);
    break;
  case 3:
    talk_tcp(in, false);
    break;
  case 4:
    talk_tcp(in, true);
    break;
  case 5:
    talk_ppp(in);
    break;
  case 6:
    decode_streams(structo_fuzz::octets(in.rest()));
    break;
  default: {
    arp_table<4> arp(our_mac, us4);
    each_message(in, [&](const octets &m, std::uint64_t now) {
      (void)arp.handle(m, now);
      (void)arp.lookup(them4, now);
      for (int i = 0; i < 16 && arp.poll(now); ++i) {
      }
    });
    break;
  }
  }
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
