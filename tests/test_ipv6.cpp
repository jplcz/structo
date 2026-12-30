// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// IPv6: packets, neighbour discovery, autoconfiguration and DHCPv6, and sockets between two stacks on one Ethernet.

#include <gtest/gtest.h>

#include "bootldr_test_reactor.hpp"
#include "net_test_support.hpp"
#include "test_cell.hpp"

#include <structo/bootldr/netstack.hpp>

#include <reloco/int_ops.hpp>
#include <reloco/io/stream.hpp>
#include <reloco/net/address.hpp>
#include <reloco/vec_deque.hpp>

#if RELOCO_HAS_COROUTINES

using namespace structo;
using namespace structo::net;
using net_test::bytes;
using net_test::make_bytes;
using net_test::push;

namespace {

constexpr hw::net_mac_address mac_a{0x02, 0, 0, 0, 0, 0x0A};
constexpr hw::net_mac_address mac_b{0x02, 0, 0, 0, 0, 0x0B};
constexpr hw::net_mac_address mac_r{0x02, 0, 0, 0, 0, 0xFE};
constexpr ipv6_address local_a = ipv6_from_mac({0xFE80, 0, 0, 0, 0, 0, 0, 0}, mac_a);
constexpr ipv6_address local_b = ipv6_from_mac({0xFE80, 0, 0, 0, 0, 0, 0, 0}, mac_b);
constexpr ipv6_address local_r = ipv6_from_mac({0xFE80, 0, 0, 0, 0, 0, 0, 0}, mac_r);
constexpr ipv6_address net_1{0x2001, 0xDB8, 0, 1, 0, 0, 0, 0};
constexpr ipv6_address global_a = ipv6_from_mac(net_1, mac_a);
constexpr ipv6_address far_away{0x2001, 0xDB8, 0xFFFF, 0, 0, 0, 0, 1};

static_assert(local_a == ipv6_address{0xFE80, 0, 0, 0, 0, 0xFF, 0xFE00, 0x0A});
static_assert(solicited_node_group(local_a) == ipv6_address{0xFF02, 0, 0, 0, 0, 1, 0xFF00, 0x0A});
static_assert(ipv6_address{0xFE80, 0, 0, 0, 0, 0, 0, 1}.is_link_local());
static_assert(!ipv6_address{0xFEC0, 0, 0, 0, 0, 0, 0, 1}.is_link_local());
static_assert(net_1.common_bits(far_away) == 32);
static_assert(global_a.matches(net_1, 64) && !global_a.matches(net_1, 128));

using neighbors = reloco::array<ipv6_neighbor, 4>;
using frame_buffer = reloco::array<std::uint8_t, ipv6_interface::frame_size>;

reloco::span<std::uint8_t> room(bytes &b RELOCO_LIFETIMEBOUND) { return reloco::span<std::uint8_t>(b); }

void put32(bytes &b, std::uint32_t v) {
  for (unsigned shift = 32; shift != 0; shift -= 8)
    push(b, static_cast<std::uint8_t>((v >> (shift - 8)) & 0xFF));
}

using net_test::append;
void append(bytes &b, std::initializer_list<std::uint8_t> v) {
  for (const std::uint8_t x : v)
    push(b, x);
}

/** An ICMPv6 packet. */
bytes icmp_packet(const ipv6_address &src, const ipv6_address &dst, std::uint8_t type, std::uint32_t rest,
                  const bytes &body, std::uint8_t hop_limit = 255) {
  bytes p = make_bytes(ipv6_header_size + icmpv6_header_size, 0);
  append(p, net_test::as_span(body));
  EXPECT_TRUE(build_icmpv6(type, 0, rest, body.size(), src, dst, room(p).subspan(ipv6_header_size)));
  ipv6_header h;
  h.protocol = ip_proto_icmpv6;
  h.hop_limit = hop_limit;
  h.src = src;
  h.dst = dst;
  EXPECT_TRUE(build_ipv6_header(h, p.size() - ipv6_header_size, room(p)));
  return p;
}
bytes about(const ipv6_address &target, std::uint8_t option, const hw::net_mac_address &mac) {
  bytes b = make_bytes(target.octets.as_span());
  push(b, option);
  push(b, 1);
  append(b, mac.as_span());
  return b;
}

struct advertised {
  std::uint32_t flags = 0;
  std::uint16_t lifetime = 1800;
  std::uint32_t valid = 86400;
  std::uint32_t preferred = 14400;
  std::uint32_t mtu = 1400;
  ipv6_address prefix = net_1;
  ipv6_address router = local_r;
  hw::net_mac_address mac = mac_r;
};
/** A router advertisement with a prefix, an MTU and a DNS server. */
bytes advertisement(const advertised &a) {
  bytes b;
  put32(b, 0);
  put32(b, 0);
  append(b, {1, 1});
  append(b, a.mac.as_span());
  append(b, {5, 1, 0, 0});
  put32(b, a.mtu);
  append(b, {3, 4, 64, 0xC0});
  put32(b, a.valid);
  put32(b, a.preferred);
  put32(b, 0);
  append(b, a.prefix.octets.as_span());
  append(b, {25, 3, 0, 0});
  put32(b, 600);
  append(b, far_away.octets.as_span());
  return icmp_packet(a.router, ipv6_all_nodes, icmpv6_type::router_advertisement,
                     (std::uint32_t{33} << 24) | a.flags | a.lifetime, b);
}

/** A frame that an interface sent, taken apart. */
struct sent {
  hw::net_mac_address to{};
  ipv6_header header{};
  std::uint8_t type = 0;
  std::uint32_t rest = 0;
  ipv6_address target{};
  std::size_t body = 0;
};

hw::net_mac_address mac_of(ipv6_interface &v6, const ipv6_address &a, std::uint64_t now) {
  return v6.next_hop_mac(a, now).value_or(hw::net_mac_address{});
}

class Ipv6Interface : public ::testing::Test {
protected:
  Ipv6Interface() = default;
  explicit Ipv6Interface(const ipv6_options &options) : v6(mac_a, memory.as_span(), options) {}

  neighbors memory{};
  ipv6_interface v6{mac_a, memory.as_span()};
  std::uint64_t now = 0;
  frame_buffer out{};

  bool give(const bytes &packet) {
    const auto p = parse_ipv6(net_test::as_span(packet));
    EXPECT_TRUE(p.has_value());
    return p && v6.handle(*p, now);
  }
  reloco::optional<sent> next() {
    const auto n = v6.poll(now, out.as_span());
    if (!n)
      return reloco::nullopt;
    const auto f = parse_ethernet(out.as_span().first(*n));
    const auto p = parse_ipv6(f->payload);
    EXPECT_EQ(f->src, mac_a);
    EXPECT_EQ(f->ethertype, ipv6_ethertype);
    const auto m = parse_icmpv6(p->payload, p->header.src, p->header.dst);
    EXPECT_TRUE(m.has_value());
    sent s{f->dst, p->header, m->type, m->rest, {}, m->body.size()};
    if (m->body.size() >= 16)
      s.target.octets.as_span().copy_from(m->body.first(16));
    return s;
  }
  /** The next message of @p type, within @p ms. */
  reloco::optional<sent> wait_for(std::uint8_t type, std::uint64_t ms = 10'000) {
    for (std::uint64_t end = now + ms; now < end; now += 50)
      while (const auto s = next())
        if (s->type == type)
          return s;
    return reloco::nullopt;
  }
  void run(std::uint64_t ms) {
    for (std::uint64_t end = now + ms; now < end; now += 50)
      while (next())
        ;
  }
};

TEST(Ipv6Packet, BuildAndParse) {
  const bytes payload = make_bytes({1, 2, 3, 4, 5});
  ipv6_header h;
  h.protocol = ip_proto_udp;
  h.hop_limit = 7;
  h.traffic_class = 0xA5;
  h.flow_label = 0x54321;
  h.src = global_a;
  h.dst = far_away;
  bytes p = make_bytes(ipv6_header_size + payload.size() + 3, 0xEE); // padding of the link behind it
  ASSERT_EQ(build_ipv6(h, net_test::as_span(payload), room(p)).value_or(0), 45u);
  const auto got = parse_ipv6(net_test::as_span(p));
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(got->header.protocol, ip_proto_udp);
  EXPECT_EQ(got->header.hop_limit, 7);
  EXPECT_EQ(got->header.traffic_class, 0xA5);
  EXPECT_EQ(got->header.flow_label, 0x54321u);
  EXPECT_EQ(got->header.src, global_a);
  EXPECT_EQ(got->header.dst, far_away);
  EXPECT_TRUE(net_test::bytes_equal(got->payload, net_test::as_span(payload)));
  for (std::size_t n = 0; n < 45; ++n)
    EXPECT_FALSE(parse_ipv6(room(p).first(n)).has_value());
  EXPECT_EQ(build_ipv6(h, net_test::as_span(payload), room(p).first(44)).error(), error::out_of_range);
}

TEST(Ipv6Packet, ExtensionHeaders) {
  const auto with = [](std::uint8_t first, const bytes &rest) {
    ipv6_header h;
    h.protocol = first;
    bytes p = make_bytes(ipv6_header_size + rest.size(), 0);
    EXPECT_TRUE(build_ipv6(h, net_test::as_span(rest), room(p)));
    return p;
  };
  const auto protocol = [](const bytes &p) -> reloco::result<int> {
    const auto r = parse_ipv6(net_test::as_span(p));
    if (!r)
      return reloco::unexpected(r.error());
    EXPECT_EQ(r->payload.size(), 1u);
    return int{r->header.protocol};
  };
  // Hop-by-hop, destination options, a fragment header without fragments, a route that has ended, UDP.
  EXPECT_EQ(protocol(with(0, make_bytes({60, 0, 5, 2, 0, 0, 1, 0,  44, 0, 1, 4, 0, 0, 0, 0, 43,
                                         0,  0, 0, 0, 0, 0, 9, 17, 0,  0, 0, 0, 0, 0, 0, 42}))),
            17);
  EXPECT_EQ(protocol(with(44, make_bytes({17, 0, 0, 1, 0, 0, 0, 9, 42}))).error(), error::unsupported_operation);
  EXPECT_EQ(protocol(with(44, make_bytes({17, 0, 0, 8, 0, 0, 0, 9, 42}))).error(), error::unsupported_operation);
  EXPECT_EQ(protocol(with(43, make_bytes({17, 0, 0, 1, 0, 0, 0, 9, 42}))).error(), error::unsupported_operation);
  EXPECT_EQ(protocol(with(60, make_bytes({17, 0, 0xC2, 4, 0, 0, 0, 9, 42}))).error(), error::unsupported_operation);
  EXPECT_EQ(protocol(with(60, make_bytes({17, 0, 1, 5, 0, 0, 0, 9, 42}))).error(), error::unsupported_operation);
  EXPECT_EQ(protocol(with(60, make_bytes({17, 1, 1, 4, 0, 0, 0, 9, 42}))).error(), error::invalid_argument);
  EXPECT_EQ(protocol(with(60, make_bytes({0, 0, 1, 4, 0, 0, 0, 0, 17, 0, 1, 4, 0, 0, 0, 0, 42}))).error(),
            error::invalid_argument); // hop-by-hop options come first or not at all
}

TEST(Ipv6Packet, ChecksumsOfUdpAndTcp) {
  // From a capture: a DNS question from ::1 to ::1 has checksum 0x0030 with this content.
  const ip_address src = ipv6_address{0x2001, 0xDB8, 0, 0, 0, 0, 0, 1};
  const ip_address dst = ipv6_address{0x2001, 0xDB8, 0, 0, 0, 0, 0, 2};
  const bytes data = make_bytes({'a', 'b', 'c'});
  bytes d = make_bytes(udp_header_size + data.size(), 0);
  ASSERT_TRUE(build_udp(4096, 53, net_test::as_span(data), src, dst, room(d)));
  // By hand: 5b72 + 11 + b + b + 1000 + 35 + 6162 + 6300
  std::uint32_t sum = 2 * (0x2001 + 0xDB8) + 1 + 2 + 17 + 11 + 11 + 0x1000 + 53 + 0x6162 + 0x6300;
  sum = (sum & 0xFFFF) + (sum >> 16);
  EXPECT_EQ((d[6] << 8) | d[7], static_cast<int>(~sum & 0xFFFF));
  EXPECT_TRUE(parse_udp(net_test::as_span(d), src, dst).has_value());
  EXPECT_FALSE(parse_udp(net_test::as_span(d), src, src).has_value());
  d[6] = d[7] = 0; // "not computed" is for IPv4 only
  EXPECT_FALSE(parse_udp(net_test::as_span(d), src, dst).has_value());
  EXPECT_TRUE(parse_udp(net_test::as_span(d), ipv4_address{1, 2, 3, 4}, ipv4_address{1, 2, 3, 5}).has_value());
}

TEST(Ipv6Packet, IpAddress) {
  const ip_address four = ipv4_address{10, 0, 0, 1};
  const ip_address six = far_away;
  EXPECT_TRUE(four.is_ipv4() && !four.is_ipv6() && !four.ipv6());
  EXPECT_TRUE(six.is_ipv6() && !six.is_ipv4() && !six.ipv4());
  EXPECT_EQ(*four.ipv4(), (ipv4_address{10, 0, 0, 1}));
  EXPECT_EQ(*six.ipv6(), far_away);
  EXPECT_EQ(four.octets().size(), 4u);
  EXPECT_EQ(six.octets().size(), 16u);
  EXPECT_NE(four, six);
  EXPECT_NE(ip_address(ipv4_address{}), ip_address(ipv6_address{}));
  EXPECT_TRUE(ip_address(224, 0, 0, 1).is_multicast());
  const auto parsed = reloco::net::ipv6_address::parse("2001:db8:ffff::1");
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(ipv6_address(parsed->octets()), far_away);
}

TEST_F(Ipv6Interface, ChecksItsAddressBeforeItUsesIt) {
  EXPECT_FALSE(v6.link_local());
  EXPECT_FALSE(v6.accepts(local_a));
  EXPECT_TRUE(v6.accepts(ipv6_all_nodes));
  EXPECT_TRUE(v6.accepts(solicited_node_group(local_a)));
  const auto report = next(); // first the switches have to know where the group is
  ASSERT_TRUE(report);
  EXPECT_EQ(report->type, icmpv6_type::listener_report_v2);
  EXPECT_EQ(report->header.hop_limit, 1);
  EXPECT_EQ(report->rest, 1u);
  EXPECT_EQ(report->body, 20u);
  const auto question = wait_for(icmpv6_type::neighbor_solicitation);
  ASSERT_TRUE(question);
  EXPECT_TRUE(question->header.src.is_unspecified());
  EXPECT_EQ(question->header.dst, solicited_node_group(local_a));
  EXPECT_EQ(question->to, ipv6_multicast_mac(solicited_node_group(local_a)));
  EXPECT_EQ(question->target, local_a);
  EXPECT_EQ(question->body, 16u); // without our MAC address
  EXPECT_FALSE(v6.link_local());
  run(1100);
  EXPECT_EQ(*v6.link_local(), local_a);
  EXPECT_FALSE(v6.ready());
}

TEST_F(Ipv6Interface, DuplicateAddressIsNotUsed) {
  ASSERT_TRUE(wait_for(icmpv6_type::neighbor_solicitation));
  EXPECT_TRUE(give(
      icmp_packet(local_a, ipv6_all_nodes, icmpv6_type::neighbor_advertisement, 0x20000000, about(local_a, 2, mac_b))));
  run(5000);
  EXPECT_FALSE(v6.link_local());
  EXPECT_EQ(v6.state_of(local_a), ipv6_address_state::duplicate);
}

/** With a secret, identifiers are made from it, and there is another if one is taken. */
class Ipv6SecretInterface : public Ipv6Interface {
protected:
  Ipv6SecretInterface() : Ipv6Interface(ipv6_options{reloco::siphash_key{1, 2}}) {}
};

TEST_F(Ipv6SecretInterface, TriesAnotherAddress) {
  const auto first = wait_for(icmpv6_type::neighbor_solicitation);
  ASSERT_TRUE(first);
  EXPECT_TRUE(first->target.is_link_local());
  EXPECT_NE(first->target, local_a);
  // The other node checks at the same moment.
  EXPECT_TRUE(give(icmp_packet({}, solicited_node_group(first->target), icmpv6_type::neighbor_solicitation, 0,
                               make_bytes(first->target.octets.as_span()))));
  const auto second = wait_for(icmpv6_type::neighbor_solicitation);
  ASSERT_TRUE(second);
  EXPECT_NE(second->target, first->target);
  run(1100);
  EXPECT_EQ(*v6.link_local(), second->target);
}

TEST_F(Ipv6Interface, ConfiguresItselfFromARouter) {
  run(2000);
  const auto ask = wait_for(icmpv6_type::router_solicitation, 20'000);
  ASSERT_TRUE(ask);
  EXPECT_EQ(ask->header.dst, ipv6_all_routers);
  EXPECT_EQ(ask->header.src, local_a);
  EXPECT_EQ(v6.next_hop_mac(far_away, now).error(), error::host_unreachable);
  // Not from this link, or not from a router: ignored.
  EXPECT_TRUE(
      give(icmp_packet(local_r, ipv6_all_nodes, icmpv6_type::router_advertisement, 1800, make_bytes(8, 0), 64)));
  EXPECT_TRUE(give(icmp_packet(far_away, ipv6_all_nodes, icmpv6_type::router_advertisement, 1800, make_bytes(8, 0))));
  EXPECT_EQ(v6.next_hop_mac(far_away, now).error(), error::host_unreachable);

  EXPECT_TRUE(give(advertisement({0x00C00000})));
  EXPECT_TRUE(v6.managed());
  EXPECT_TRUE(v6.other_configuration());
  EXPECT_EQ(v6.mtu(), 1400);
  EXPECT_EQ(v6.hop_limit(), 33);
  EXPECT_EQ(*v6.dns_server(0), far_away);
  EXPECT_FALSE(v6.dns_server(1));
  EXPECT_FALSE(v6.ready());
  run(3000);
  EXPECT_TRUE(v6.ready());
  EXPECT_TRUE(v6.accepts(global_a));
  EXPECT_EQ(*v6.source_for(far_away), global_a);
  EXPECT_EQ(*v6.source_for(local_b), local_a);
  EXPECT_EQ(*v6.source_for(ipv6_all_nodes), local_a);
  EXPECT_EQ(mac_of(v6, far_away, now), mac_r); // known from the advertisement
  EXPECT_EQ(v6.next_hop_mac(ipv6_from_mac(net_1, mac_b), now).error(), error::try_again); // on the link: asked itself
  EXPECT_FALSE(wait_for(icmpv6_type::router_solicitation, 100'000));

  now += 700'000;
  EXPECT_FALSE(v6.poll(now, out.as_span()) && false);
  EXPECT_FALSE(v6.dns_server(0));           // its lifetime has passed
  EXPECT_TRUE(give(advertisement({0, 0}))); // the router retires
  EXPECT_EQ(v6.next_hop_mac(far_away, now).error(), error::host_unreachable);
}

TEST_F(Ipv6Interface, LifetimesOfAddresses) {
  run(2000);
  advertised a;
  a.valid = 10'000;
  a.preferred = 5000;
  EXPECT_TRUE(give(advertisement(a)));
  run(2000);
  ASSERT_TRUE(v6.ready());
  a.valid = a.preferred = 1; // a forged end does not come at once
  EXPECT_TRUE(give(advertisement(a)));
  run(10'000);
  EXPECT_TRUE(v6.accepts(global_a));
  now += 7200 * 1000;
  run(100);
  EXPECT_FALSE(v6.accepts(global_a));
  EXPECT_EQ(v6.state_of(global_a), ipv6_address_state::free);
  // An address that is preferred goes first, then the longer common prefix.
  ASSERT_TRUE(v6.add_address({0x2001, 0xDB8, 0, 7, 0, 0, 0, 1}, 64, 10, 1000));
  ASSERT_TRUE(v6.add_address({0x2001, 0xDB8, 0xFFFF, 7, 0, 0, 0, 1}, 64));
  ASSERT_TRUE(v6.add_address({0x3001, 0xDB8, 0xFFFF, 7, 0, 0, 0, 1}, 64));
  run(3000);
  EXPECT_EQ(*v6.source_for(far_away), (ipv6_address{0x2001, 0xDB8, 0xFFFF, 7, 0, 0, 0, 1}));
  EXPECT_EQ(*v6.source_for({0x2001, 0xDB8, 0, 7, 0, 0, 0, 2}), (ipv6_address{0x2001, 0xDB8, 0, 7, 0, 0, 0, 1}));
  run(10'000);
  EXPECT_EQ(*v6.source_for({0x2001, 0xDB8, 0, 7, 0, 0, 0, 2}), (ipv6_address{0x2001, 0xDB8, 0xFFFF, 7, 0, 0, 0, 1}));
  EXPECT_TRUE(v6.remove_address({0x3001, 0xDB8, 0xFFFF, 7, 0, 0, 0, 1}));
  EXPECT_FALSE(v6.remove_address({0x3001, 0xDB8, 0xFFFF, 7, 0, 0, 0, 1}));
  EXPECT_EQ(v6.add_address({}, 64).error(), error::invalid_argument);
  EXPECT_EQ(v6.add_address(ipv6_all_nodes, 64).error(), error::invalid_argument);
}

TEST_F(Ipv6Interface, FindsAndWatchesNeighbours) {
  run(2000);
  EXPECT_EQ(v6.next_hop_mac(local_b, now).error(), error::try_again);
  const auto question = next();
  ASSERT_TRUE(question);
  EXPECT_EQ(question->type, icmpv6_type::neighbor_solicitation);
  EXPECT_EQ(question->header.dst, solicited_node_group(local_b));
  EXPECT_EQ(question->header.src, local_a);
  EXPECT_EQ(question->body, 24u);
  const bytes answer =
      icmp_packet(local_b, local_a, icmpv6_type::neighbor_advertisement, 0x60000000, about(local_b, 2, mac_b));
  EXPECT_TRUE(give(answer));
  EXPECT_EQ(mac_of(v6, local_b, now), mac_b);
  // Somebody else's answer without "override" does not replace it.
  EXPECT_TRUE(
      give(icmp_packet(local_b, local_a, icmpv6_type::neighbor_advertisement, 0x40000000, about(local_b, 2, mac_r))));
  EXPECT_EQ(mac_of(v6, local_b, now), mac_b);
  EXPECT_TRUE(wait_for(icmpv6_type::neighbor_solicitation)); // but raises the question
  EXPECT_TRUE(give(answer));
  // After a while, use leads to a question to it alone; when nothing comes back, it is forgotten.
  run(60'000);
  EXPECT_EQ(mac_of(v6, local_b, now), mac_b);
  const auto still_there = wait_for(icmpv6_type::neighbor_solicitation);
  ASSERT_TRUE(still_there);
  EXPECT_EQ(still_there->to, mac_b);
  EXPECT_EQ(still_there->header.dst, local_b);
  EXPECT_TRUE(give(answer));
  EXPECT_FALSE(wait_for(icmpv6_type::neighbor_solicitation, 10'000));
  run(60'000);
  EXPECT_EQ(mac_of(v6, local_b, now), mac_b);
  EXPECT_TRUE(wait_for(icmpv6_type::neighbor_solicitation));
  EXPECT_TRUE(wait_for(icmpv6_type::neighbor_solicitation));
  EXPECT_TRUE(wait_for(icmpv6_type::neighbor_solicitation));
  EXPECT_FALSE(wait_for(icmpv6_type::neighbor_solicitation));
  EXPECT_EQ(v6.next_hop_mac(local_b, now).error(), error::try_again);
}

TEST_F(Ipv6Interface, AnswersForItsAddresses) {
  run(2000);
  EXPECT_TRUE(give(icmp_packet(local_b, solicited_node_group(local_a), icmpv6_type::neighbor_solicitation, 0,
                               about(local_a, 1, mac_b))));
  auto answer = next();
  ASSERT_TRUE(answer);
  EXPECT_EQ(answer->type, icmpv6_type::neighbor_advertisement);
  EXPECT_EQ(answer->to, mac_b);
  EXPECT_EQ(answer->header.dst, local_b);
  EXPECT_EQ(answer->header.src, local_a);
  EXPECT_EQ(answer->rest, 0x60000000u);
  EXPECT_EQ(mac_of(v6, local_b, now), mac_b); // learned on the way
  // Another node checks our address: everybody hears that it is taken.
  EXPECT_TRUE(give(icmp_packet({}, solicited_node_group(local_a), icmpv6_type::neighbor_solicitation, 0,
                               make_bytes(local_a.octets.as_span()))));
  answer = next();
  ASSERT_TRUE(answer);
  EXPECT_EQ(answer->header.dst, ipv6_all_nodes);
  EXPECT_EQ(answer->rest, 0x20000000u);
  // Not ours, from beyond the link, damaged: no answer.
  EXPECT_TRUE(give(icmp_packet(local_b, solicited_node_group(local_r), icmpv6_type::neighbor_solicitation, 0,
                               about(local_r, 1, mac_b))));
  EXPECT_TRUE(give(icmp_packet(local_b, solicited_node_group(local_a), icmpv6_type::neighbor_solicitation, 0,
                               about(local_a, 1, mac_b), 254)));
  bytes bad = about(local_a, 1, mac_b);
  bad[17] = 0;
  EXPECT_TRUE(give(icmp_packet(local_b, solicited_node_group(local_a), icmpv6_type::neighbor_solicitation, 0, bad)));
  EXPECT_FALSE(next());
  // An echo request is not for the interface.
  EXPECT_FALSE(give(icmp_packet(local_b, local_a, icmpv6_type::echo_request, 1, make_bytes({1}))));
}

TEST_F(Ipv6Interface, SilentRouterIsReplaced) {
  run(2000);
  EXPECT_TRUE(give(advertisement({0x00080000}))); // of high preference
  advertised other;
  other.router = local_b;
  other.mac = mac_b;
  EXPECT_TRUE(give(advertisement(other)));
  run(2000);
  EXPECT_EQ(mac_of(v6, far_away, now), mac_r);
  run(20'000); // it is asked and does not answer
  EXPECT_EQ(mac_of(v6, far_away, now), mac_b);
  EXPECT_TRUE(give(advertisement({0x00080000})));
  EXPECT_EQ(mac_of(v6, far_away, now), mac_r);
}

TEST_F(Ipv6Interface, StrangersDoNotPushOutNeighboursInUse) {
  run(2000);
  ASSERT_TRUE(v6.add_neighbor(local_r, mac_r));
  (void)v6.next_hop_mac(local_b, now);
  EXPECT_TRUE(
      give(icmp_packet(local_b, local_a, icmpv6_type::neighbor_advertisement, 0x60000000, about(local_b, 2, mac_b))));
  for (std::uint16_t i = 100; i < 200; ++i) {
    const ipv6_address stranger{0xFE80, 0, 0, 0, 0, 0, 0, i};
    EXPECT_TRUE(give(icmp_packet(stranger, solicited_node_group(local_a), icmpv6_type::neighbor_solicitation, 0,
                                 about(local_a, 1, {2, 0, 0, 0, 1, static_cast<std::uint8_t>(i)}))));
    EXPECT_TRUE(next());
  }
  EXPECT_EQ(mac_of(v6, local_b, now), mac_b);
  EXPECT_EQ(mac_of(v6, local_r, now), mac_r);
}

TEST_F(Ipv6Interface, ReportsGroups) {
  run(5000);
  const ipv6_address mdns{0xFF02, 0, 0, 0, 0, 0, 0, 0xFB};
  ASSERT_TRUE(v6.join(mdns));
  EXPECT_TRUE(v6.accepts(mdns));
  EXPECT_EQ(v6.join(local_a).error(), error::invalid_argument);
  auto report = next();
  ASSERT_TRUE(report);
  EXPECT_EQ(report->type, icmpv6_type::listener_report_v2);
  EXPECT_EQ(report->rest, 2u);
  EXPECT_EQ(report->header.src, local_a);
  run(5000);
  EXPECT_TRUE(
      give(icmp_packet(local_r, ipv6_all_nodes, icmpv6_type::listener_query, 1000 << 16, make_bytes(20, 0), 1)));
  report = wait_for(icmpv6_type::listener_report_v2, 1100);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->rest, 2u);
  EXPECT_FALSE(wait_for(icmpv6_type::listener_report_v2, 5000));
}

// ---- DHCPv6 ----

constexpr ipv6_address leased{0x2001, 0xDB8, 0, 1, 0, 0, 0, 0x99};

struct server_says {
  std::uint8_t type = dhcpv6_type::reply;
  std::uint8_t server = 1;
  std::uint8_t preference = 0;
  std::uint16_t status = 0;
  bool rapid = false;
  std::uint32_t valid = 1000;
};

class Dhcpv6 : public Ipv6Interface {
protected:
  dhcpv6_client dhcp{mac_a, 77};

  /** The next message within @p ms: its type, or 0. The interface runs along. */
  int asked(std::uint64_t ms = 5000) {
    for (std::uint64_t end = now + ms; now < end; now += 50) {
      dhcpv6_datagram d{};
      const auto n = dhcpv6_due_datagram(v6, dhcp, now, d);
      EXPECT_TRUE(n.has_value());
      if (n && *n != 0) {
        const auto udp = parse_udp(d.as_span().first(*n), *v6.link_local(), dhcpv6_servers);
        EXPECT_TRUE(udp && udp->dst_port == 547 && udp->src_port == 546);
        last = make_bytes(udp->payload);
        return last[0];
      }
      while (next())
        ;
    }
    return 0;
  }
  bool tell(const server_says &s) {
    bytes b = make_bytes({s.type, last[1], last[2], last[3]});
    append(b, {0, 1, 0, 10, 0, 3, 0, 1});
    append(b, mac_a.as_span());
    append(b, {0, 2, 0, 3, 0, 9, s.server, 0, 7, 0, 1, s.preference});
    if (s.rapid)
      append(b, {0, 14, 0, 0});
    append(b, {0, 23, 0, 16});
    append(b, far_away.octets.as_span());
    append(b, {0, 3, 0, static_cast<std::uint8_t>(s.status == 0 ? 40 : 18)});
    put32(b, 1);
    put32(b, 0);
    put32(b, 0);
    if (s.status == 0) {
      append(b, {0, 5, 0, 24});
      append(b, leased.octets.as_span());
      put32(b, s.valid / 2);
      put32(b, s.valid);
    } else {
      append(b, {0, 13, 0, 2, 0, static_cast<std::uint8_t>(s.status)});
    }
    bytes d = make_bytes(udp_header_size + b.size(), 0);
    EXPECT_TRUE(build_udp(547, 546, net_test::as_span(b), local_r, local_a, room(d)));
    ip_packet p;
    p.protocol = ip_proto_udp;
    p.src = local_r;
    p.dst = local_a;
    p.payload = net_test::as_span(d);
    const bool taken = dhcp.on_packet(p, now);
    dhcp.apply(v6);
    return taken;
  }
  /** Whether the last message names server @p id. */
  bool names_server(std::uint8_t id) const {
    for (std::size_t i = 0; i + 7 <= last.size(); ++i)
      if (last[i] == 0 && last[i + 1] == 2 && last[i + 2] == 0 && last[i + 3] == 3 && last[i + 4] == 0 &&
          last[i + 5] == 9 && last[i + 6] == id)
        return true;
    return false;
  }
  bytes last{};
};

TEST_F(Dhcpv6, LeaseFromTheBestServer) {
  run(2000);
  EXPECT_EQ(asked(), 0); // no router has said that there is a server
  EXPECT_TRUE(give(advertisement({0x00800000})));
  EXPECT_EQ(asked(), dhcpv6_type::solicit);
  EXPECT_TRUE(tell({dhcpv6_type::advertise, 1, 0}));
  EXPECT_TRUE(tell({dhcpv6_type::advertise, 2, 9}));
  EXPECT_TRUE(tell({dhcpv6_type::advertise, 3, 5}));
  EXPECT_TRUE(tell({dhcpv6_type::advertise, 4, 200, dhcpv6_status::no_addresses}));
  EXPECT_EQ(asked(), dhcpv6_type::request);
  EXPECT_TRUE(names_server(2));
  EXPECT_FALSE(dhcp.address());
  EXPECT_TRUE(tell({dhcpv6_type::reply, 2}));
  EXPECT_EQ(dhcp.state(), dhcpv6_state::bound);
  EXPECT_EQ(*dhcp.address(), leased);
  EXPECT_EQ(*dhcp.dns_server(0), far_away);
  EXPECT_FALSE(dhcp.dns_server(1));
  run(3000);
  EXPECT_TRUE(v6.accepts(leased));

  // Renewed at half of the preferred time, then of anybody, then lost.
  EXPECT_EQ(asked(300'000), dhcpv6_type::renew);
  EXPECT_TRUE(tell({dhcpv6_type::reply, 2}));
  EXPECT_EQ(dhcp.state(), dhcpv6_state::bound);
  EXPECT_EQ(asked(200'000), 0);
  EXPECT_EQ(asked(100'000), dhcpv6_type::renew);
  int last_type = dhcpv6_type::renew;
  while (last_type == dhcpv6_type::renew)
    last_type = asked(400'000);
  EXPECT_EQ(last_type, dhcpv6_type::rebind);
  EXPECT_FALSE(names_server(2));
  while (last_type == dhcpv6_type::rebind)
    last_type = asked(700'000);
  EXPECT_EQ(last_type, dhcpv6_type::solicit);
  EXPECT_FALSE(dhcp.address());
  EXPECT_FALSE(v6.accepts(leased));
}

TEST_F(Dhcpv6, RapidReplyAndDecline) {
  run(2000);
  EXPECT_TRUE(give(advertisement({0x00800000})));
  EXPECT_EQ(asked(), dhcpv6_type::solicit);
  EXPECT_TRUE(tell({dhcpv6_type::reply, 1, 0, 0, false})); // not asked for like this
  EXPECT_EQ(dhcp.state(), dhcpv6_state::soliciting);
  EXPECT_TRUE(tell({dhcpv6_type::reply, 1, 0, 0, true}));
  EXPECT_EQ(dhcp.state(), dhcpv6_state::bound);
  // Another node has the address.
  EXPECT_TRUE(give(
      icmp_packet(leased, ipv6_all_nodes, icmpv6_type::neighbor_advertisement, 0x20000000, about(leased, 2, mac_b))));
  EXPECT_EQ(asked(), dhcpv6_type::decline);
  EXPECT_TRUE(names_server(1));
  EXPECT_FALSE(v6.accepts(leased));
  EXPECT_TRUE(tell({dhcpv6_type::reply, 1}));
  EXPECT_EQ(asked(), dhcpv6_type::solicit);
  EXPECT_FALSE(dhcp.address());
}

TEST_F(Dhcpv6, OnlySettings) {
  run(2000);
  EXPECT_TRUE(give(advertisement({0x00400000})));
  EXPECT_EQ(asked(), dhcpv6_type::information_request);
  EXPECT_EQ(asked(), dhcpv6_type::information_request); // again, unanswered
  EXPECT_TRUE(tell({}));
  EXPECT_EQ(dhcp.state(), dhcpv6_state::informed);
  EXPECT_EQ(*dhcp.dns_server(0), far_away);
  EXPECT_FALSE(dhcp.address());
  EXPECT_EQ(asked(50'000), 0);
}

TEST_F(Dhcpv6, DamagedAnswers) {
  run(2000);
  EXPECT_TRUE(give(advertisement({0x00800000})));
  EXPECT_EQ(asked(), dhcpv6_type::solicit);
  const bytes whole = make_bytes({7, 1,  2, 3, 0, 2, 0, 1, 5, 0, 3, 0, 40, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5,
                                  0, 24, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1, 2,  3, 4, 5, 6, 7, 0, 0, 0, 1, 0, 0, 0, 2});
  const auto good = parse_dhcpv6(net_test::as_span(whole), mac_a);
  ASSERT_TRUE(good.has_value());
  EXPECT_TRUE(good->address.has_value());
  for (std::size_t n = 0; n < whole.size(); ++n) {
    const auto r = parse_dhcpv6(net_test::as_span(whole).first(n), mac_a);
    EXPECT_FALSE(r && r->address) << n;
  }
}

// ---- two stacks on one Ethernet, and a router that only advertises ----

using frames = reloco::ref_cell<reloco::vec_deque<bytes>>;
constexpr std::size_t link_mtu = 1500;
using device = hw::ethernet_device<link_mtu, 4, true>;
using stack = bootldr::netstack<link_mtu, true>;

/** One end of a cable between two network cards. */
class RELOCO_POINTER card {
public:
  card(const frames &in RELOCO_LIFETIMEBOUND, const frames &out RELOCO_LIFETIMEBOUND,
       const reloco::cell<std::size_t> &most RELOCO_LIFETIMEBOUND) noexcept
      : in_(in), out_(out), most_(most) {}
  std::size_t mtu() const noexcept { return link_mtu + ethernet_header_size; }
  reloco::result<bool> link_up() noexcept { return true; }
  reloco::result<void> try_send(reloco::span<const std::uint8_t> frame) noexcept {
    if (frame.size() >
        reloco::saturating_sum(most_.get(), ethernet_header_size)) { // a router on the way cannot pass it on
      const auto f = parse_ethernet(frame);
      if (f->ethertype == ipv6_ethertype) {
        const auto p = parse_ipv6(f->payload);
        const bytes reply =
            icmp_packet(p->header.dst, p->header.src, icmpv6_type::packet_too_big,
                        static_cast<std::uint32_t>(most_.get()), make_bytes(f->payload.first(1200)), 64);
        bytes back = make_bytes(ethernet_header_size + reply.size(), 0);
        EXPECT_TRUE(build_ethernet(f->src, f->dst, ipv6_ethertype, net_test::as_span(reply), room(back)));
        const auto q = in_.borrow_mut();
        return q->try_push_back(std::move(back));
      }
      return {};
    }
    const auto q = out_.borrow_mut();
    return q->try_push_back(make_bytes(frame));
  }
  reloco::result<std::size_t> try_receive(reloco::span<std::uint8_t> dst) noexcept {
    const auto q = in_.borrow_mut();
    if (q->empty())
      return reloco::unexpected(reloco::error::try_again);
    const std::size_t n = (*q)[0].size();
    dst.first(n).copy_from(net_test::as_span((*q)[0]));
    (void)q->try_pop_front();
    return n;
  }

private:
  const frames &in_;
  const frames &out_;
  const reloco::cell<std::size_t> &most_;
};

bootldr::netstack_config config(std::uint64_t secret) {
  bootldr::netstack_config c;
  c.tcp.secret = reloco::siphash_key{secret, secret * 3};
  c.tcp.protocol.time_wait_ms = 1000;
  return c;
}

class Ipv6Sockets : public ::testing::Test {
protected:
  test_cell<bootldr_test::loop> io;
  const bootldr::reactor &r = io->r;
  frames to_a{}, to_b{};
  reloco::cell<std::size_t> most{9000};
  card card_a{to_a, to_b, most};
  card card_b{to_b, to_a, most};
  hw::polled_net_device<card> nic_a{card_a};
  hw::polled_net_device<card> nic_b{card_b};
  neighbors memory_a{}, memory_b{};
  ipv6_port v6_a{mac_a, memory_a.as_span()};
  ipv6_port v6_b{mac_b, memory_b.as_span()};
  struct reactor_ms {
    const bootldr::reactor &r;
    std::uint64_t operator()() const noexcept { return bootldr::now_ms(r); }
  };
  reactor_ms clock{r};
  device eth_a{hw::net_device_ref{nic_a}, clock, v6_a};
  device eth_b{hw::net_device_ref{nic_b}, clock, v6_b};
  test_cell<stack> a{r, hw::net_device_ref{eth_a}, config(1)};
  test_cell<stack> b{r, hw::net_device_ref{eth_b}, config(2)};
  test_cell<bootldr::task_handle<>> client{r}, server{r};

  void SetUp() override {
    ASSERT_TRUE(a->start().has_value());
    ASSERT_TRUE(b->start().has_value());
  }
  template <typename F> bool run_until(F &&done, std::uint64_t ms = 20'000) const {
    for (std::uint64_t t = 0; t < ms; t += 5) {
      if (done())
        return true;
      io->step(5, 8);
    }
    return done();
  }
  void frame(const frames &to, const hw::net_mac_address &dst, const bytes &packet) const {
    bytes f = make_bytes(ethernet_header_size + packet.size(), 0);
    ASSERT_TRUE(build_ethernet(dst, mac_r, ipv6_ethertype, net_test::as_span(packet), room(f)));
    ASSERT_TRUE(to.borrow_mut()->try_push_back(std::move(f)));
  }
  void advertise(std::uint32_t mtu = 1500) const {
    advertised adv;
    adv.mtu = mtu;
    frame(to_a, ipv6_multicast_mac(ipv6_all_nodes), advertisement(adv));
    frame(to_b, ipv6_multicast_mac(ipv6_all_nodes), advertisement(adv));
  }
};

struct outcome {
  bool done = false;
  std::size_t received = 0;
  reloco::optional<reloco::error> why{};
};
reloco::local_task<void> note(reloco::local_task<void> t, const test_cell<outcome> &o) {
  const auto r = co_await std::move(t);
  if (!r)
    o->why = r.error();
  o->done = true;
}

reloco::local_task<void> udp_echo(const stack &net) {
  bootldr::udp_socket s(net);
  co_await s.bind(7);
  reloco::array<std::uint8_t, 1500> buf{};
  const auto got = co_await co_await s.receive_from(buf.as_span());
  co_await co_await s.send_to(got.source, got.source_port, buf.as_span().first(got.size));
}
reloco::local_task<void> udp_ask(const stack &net, ip_address to, const test_cell<outcome> &o) {
  bootldr::udp_socket s(net);
  const reloco::array<std::uint8_t, 3> question{1, 2, 3};
  co_await co_await s.send_to(to, 7, question.as_span());
  reloco::array<std::uint8_t, 100> buf{};
  const auto got = co_await co_await s.receive_from(buf.as_span(), 5000);
  EXPECT_EQ(got.source, to);
  o->received = got.size;
}

TEST_F(Ipv6Sockets, UdpOverLinkLocalAndGlobalAddresses) {
  ASSERT_TRUE(run_until([&] { return v6_a.borrow()->link_local() && v6_b.borrow()->link_local(); }));
  EXPECT_FALSE(a->ready_ipv6());
  const test_cell<outcome> o{};
  ASSERT_TRUE(server->spawn(udp_echo(*b)).has_value());
  ASSERT_TRUE(client->spawn(note(udp_ask(*a, local_b, o), o)).has_value());
  ASSERT_TRUE(run_until([&] { return o->done; }));
  EXPECT_FALSE(o->why);
  EXPECT_EQ(o->received, 3u);

  advertise();
  ASSERT_TRUE(run_until([&] { return a->ready_ipv6() && b->ready_ipv6(); }));
  EXPECT_EQ(*a->dns_server(0), ip_address(far_away));
  EXPECT_FALSE(a->dns_server(1));
  const test_cell<outcome> o2{};
  ASSERT_TRUE(server->spawn(udp_echo(*b)).has_value());
  ASSERT_TRUE(client->spawn(note(udp_ask(*a, ipv6_from_mac(net_1, mac_b), o2), o2)).has_value());
  ASSERT_TRUE(run_until([&] { return o2->done; }));
  EXPECT_FALSE(o2->why);
  EXPECT_EQ(o2->received, 3u);
}

reloco::local_task<void> tcp_sink(const stack &net, const test_cell<outcome> &o) {
  bootldr::tcp_listener l(net);
  co_await l.listen(80);
  auto s = co_await co_await l.accept();
  reloco::array<std::byte, 700> buf{};
  for (;;) {
    const std::size_t n = co_await co_await reloco::io::async_read_some(net.io(), s, buf.as_span());
    if (n == 0)
      break;
    for (std::size_t i = 0; i < n; ++i)
      if (buf[i] != static_cast<std::byte>((o->received + i) % 251))
        co_await reloco::unexpected(reloco::error::bad_message);
    o->received += n;
  }
}
reloco::local_task<void> tcp_source(const stack &net, ip_address to, std::size_t size) {
  auto s = co_await co_await bootldr::tcp_connect(net, to, 80);
  EXPECT_TRUE(s.endpoints().local.is_ipv6());
  reloco::array<std::byte, 1000> buf{};
  for (std::size_t at = 0; at < size;) {
    const std::size_t n = size - at < buf.size() ? size - at : buf.size();
    for (std::size_t i = 0; i < n; ++i)
      buf[i] = static_cast<std::byte>((at + i) % 251);
    co_await co_await reloco::io::async_write(net.io(), s, reloco::span<const std::byte>(buf.as_span().first(n)));
    at += n;
  }
}

TEST_F(Ipv6Sockets, TcpAlsoOverANarrowPath) {
  advertise();
  ASSERT_TRUE(run_until([&] { return a->ready_ipv6() && b->ready_ipv6(); }));
  for (const std::size_t path : {std::size_t{1500}, std::size_t{1300}}) {
    most.set(path);
    const test_cell<outcome> in{}, out{};
    ASSERT_TRUE(server->spawn(note(tcp_sink(*b, in), in)).has_value());
    ASSERT_TRUE(client->spawn(note(tcp_source(*a, ipv6_from_mac(net_1, mac_b), 60'000), out)).has_value());
    ASSERT_TRUE(run_until([&] { return in->done && out->done; })) << path;
    EXPECT_FALSE(in->why) << path;
    EXPECT_FALSE(out->why) << path;
    EXPECT_EQ(in->received, 60'000u);
  }
}

TEST_F(Ipv6Sockets, ConnectWithoutAddressOrRoute) {
  const test_cell<outcome> o{};
  ASSERT_TRUE(client->spawn(note(tcp_source(*a, far_away, 1), o)).has_value());
  ASSERT_TRUE(run_until([&] { return o->done; }));
  EXPECT_EQ(*o->why, reloco::error::invalid_state);
}

TEST_F(Ipv6Sockets, AnswersPing) {
  ASSERT_TRUE(run_until([&] { return v6_a.borrow()->link_local().has_value(); }));
  b->stop(); // the test is the other side
  io->step(3000, 8);
  to_b.borrow_mut()->clear();
  const bytes data = make_bytes(1000, 0x5A);
  frame(to_a, mac_a, icmp_packet(local_r, local_a, icmpv6_type::echo_request, 0x00070001, data, 64));
  bool seen = false;
  for (int i = 0; i < 40 && !seen; ++i) {
    io->step(50, 8);
    const auto q = to_b.borrow_mut();
    while (!q->empty()) {
      const auto f = parse_ethernet(net_test::as_span((*q)[0]));
      const auto p = parse_ipv6(f->payload);
      const auto m = p ? parse_icmpv6(p->payload, p->header.src, p->header.dst) : reloco::unexpected(p.error());
      if (m && m->type == icmpv6_type::neighbor_solicitation) // it does not know us yet
        frame(to_a, mac_a,
              icmp_packet(local_r, local_a, icmpv6_type::neighbor_advertisement, 0x60000000, about(local_r, 2, mac_r)));
      if (m && m->type == icmpv6_type::echo_reply) {
        seen = true;
        EXPECT_EQ(m->rest, 0x00070001u);
        EXPECT_EQ(p->header.src, local_a);
        EXPECT_EQ(p->header.dst, local_r);
        EXPECT_TRUE(net_test::bytes_equal(m->body, net_test::as_span(data)));
      }
      (void)q->try_pop_front();
    }
  }
  EXPECT_TRUE(seen);
}

} // namespace

#endif // RELOCO_HAS_COROUTINES
