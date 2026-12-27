// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "test_cell.hpp"

#include <structo/debug/gdb_udp_port.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/vector.hpp>

#include <cstdint>
#include <string>

using structo::debug::gdb_udp_port;
namespace net = structo::net;
using u8 = std::uint8_t;
using bytes = reloco::vector<u8>;

namespace {

using mac = structo::hw::net_mac_address;
constexpr mac my_mac{2, 0, 0, 0, 0, 1};
constexpr mac gdb_mac{2, 0, 0, 0, 0, 2};
constexpr net::ipv4_address my_ip{10, 0, 0, 2};
constexpr net::ipv4_address gdb_ip{10, 0, 0, 1};

bytes copy(reloco::span<const u8> f) {
  bytes b;
  for (const u8 c : f)
    EXPECT_TRUE(b.try_push_back(c).has_value());
  return b;
}

/** A network controller with a frame on its way in, and what went out. */
struct RELOCO_OWNER fake_nic {
  reloco::vector<bytes> in;
  std::size_t at = 0;
  reloco::vector<bytes> out;
  int busy = 0;

  mac read_mac() const noexcept { return my_mac; }
  reloco::result<void> tx_submit(reloco::span<const u8> f) noexcept {
    if (busy > 0) {
      --busy;
      return reloco::unexpected(reloco::error::try_again);
    }
    EXPECT_TRUE(out.try_push_back(copy(f)).has_value());
    return {};
  }
  reloco::optional<reloco::span<const u8>> rx_peek() const noexcept RELOCO_LIFETIMEBOUND {
    const auto f = in.try_at(at);
    return f ? reloco::optional<reloco::span<const u8>>(reloco::span<const u8>(f->data(), f->size())) : reloco::nullopt;
  }
  void rx_release() noexcept { ++at; }

  void receive(bytes f RELOCO_LIFETIME_CAPTURE_BY_THIS) { ASSERT_TRUE(in.try_push_back(std::move(f)).has_value()); }
  void receive_udp(const std::string &text, std::uint16_t port = 3333, const net::ipv4_address &to = my_ip) {
    receive(udp_frame(text, port, to));
  }
  static bytes udp_frame(const std::string &text, std::uint16_t port, const net::ipv4_address &to = my_ip) {
    reloco::array<u8, 1600> data{}, udp{}, ip{}, frame{};
    std::size_t size = 0;
    for (const char c : text)
      data[size++] = static_cast<u8>(c);
    const std::size_t u =
        net::build_udp(5000, port, data.as_span().first(text.size()), gdb_ip, to, udp.as_span()).value();
    net::ipv4_header h;
    h.protocol = net::ip_proto_udp;
    h.src = gdb_ip;
    h.dst = to;
    const std::size_t n = net::build_ipv4(h, udp.as_span().first(u), ip.as_span()).value();
    const std::size_t f =
        net::build_ethernet(my_mac, gdb_mac, net::ipv4_ethertype, ip.as_span().first(n), frame.as_span()).value();
    return copy(frame.as_span().first(f));
  }
  /** The text of the UDP datagram in frame @p i that went out. */
  [[nodiscard]] std::string sent(std::size_t i) const {
    const auto f =
        net::parse_ethernet(reloco::span<const u8>(out.try_at(i).value().data(), out.try_at(i).value().size()));
    EXPECT_TRUE(f && f->dst == gdb_mac && f->src == my_mac);
    const auto p = net::parse_ipv4(f->payload);
    EXPECT_TRUE(p && p->header.src == my_ip && p->header.dst == gdb_ip);
    const auto d = net::parse_udp(p->payload, my_ip, gdb_ip);
    EXPECT_TRUE(d && d->src_port == 3333 && d->dst_port == 5000);
    std::string s;
    for (const u8 c : d->payload)
      s += static_cast<char>(c);
    return s;
  }
};

std::string take(gdb_udp_port<fake_nic> &port) {
  std::string s;
  while (const auto c = port.get())
    s += static_cast<char>(*c);
  return s;
}

} // namespace

TEST(GdbUdpPort, TalksToWhoeverWroteLast) {
  fake_nic nic;
  nic.receive_udp("$?#3f");
  nic.receive_udp("other port", 3334);
  nic.receive_udp("other host", 3333, net::ipv4_address{10, 0, 0, 3});
  nic.receive_udp("+");
  nic.busy = 3;
  {
    gdb_udp_port<fake_nic> port(nic, my_ip);
    port.put('x'); // nobody to send it to
    port.flush();
    EXPECT_EQ(take(port), "$?#3f+");
    for (const char c : std::string("$S05#b8"))
      port.put(static_cast<u8>(c));
    port.flush();
    port.flush(); // nothing left
    for (int i = 0; i < 700; ++i)
      port.put('a');
    port.flush();
  }
  ASSERT_EQ(nic.out.size(), 3u);
  EXPECT_EQ(nic.sent(0), "$S05#b8");
  EXPECT_GE(nic.out[0].size(), 60u);
  EXPECT_EQ(nic.sent(1) + nic.sent(2), std::string(700, 'a'));
}

TEST(GdbUdpPort, AnswersArpForItselfOnly) {
  fake_nic nic;
  for (const u8 host : {u8{2}, u8{3}}) {
    net::arp_packet q;
    q.op = net::arp_request;
    q.sender_mac = gdb_mac;
    q.sender_ip = gdb_ip;
    q.target_ip = net::ipv4_address{10, 0, 0, host};
    reloco::array<u8, 28> arp{};
    reloco::array<u8, 60> frame{};
    ASSERT_TRUE(net::build_arp(q, arp.as_span()).has_value());
    ASSERT_TRUE(
        net::build_ethernet(net::ethernet_broadcast_mac, gdb_mac, net::arp_ethertype, arp.as_span(), frame.as_span())
            .has_value());
    nic.receive(copy(frame.as_span()));
  }
  {
    gdb_udp_port<fake_nic> port(nic, my_ip);
    EXPECT_FALSE(port.get().has_value());
  }
  ASSERT_EQ(nic.out.size(), 1u);
  const auto f = net::parse_ethernet(reloco::span<const u8>(nic.out[0].data(), nic.out[0].size()));
  ASSERT_TRUE(f.has_value());
  const auto a = net::parse_arp(f->payload);
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(a->op, net::arp_reply);
  EXPECT_EQ(a->sender_mac, my_mac);
  EXPECT_EQ(a->sender_ip, my_ip);
  EXPECT_EQ(a->target_mac, gdb_mac);
}

TEST(GdbUdpPort, TakesFramesFromTheKernel) {
  fake_nic nic;
  const bytes mine = fake_nic::udp_frame("\x03", 3333);
  const bytes other = fake_nic::udp_frame("x", 53);
  gdb_udp_port<fake_nic> port(nic, my_ip);
  EXPECT_FALSE(port.accept(reloco::span<const u8>(other.data(), other.size())));
  EXPECT_TRUE(port.accept(reloco::span<const u8>(mine.data(), mine.size())));
  EXPECT_FALSE(port.accept({}));
  EXPECT_EQ(take(port), "\x03");
}
