// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ipv6_interface.hpp
 * @brief `structo::net::ipv6_interface`: what an Ethernet interface needs to know to speak IPv6, as a state machine
 * without I/O. C++20 only.
 *
 * - Neighbour discovery (RFC 4861): resolves addresses, notices neighbours and routers that are gone, answers for our
 *   addresses, and learns routers, prefixes, the MTU and DNS servers (RFC 8106) from router advertisements.
 * - Addresses: a link-local one, one of each advertised prefix (SLAAC, RFC 4862), and those given by hand or by
 *   `dhcpv6_client`. Each is checked for a duplicate on the link before it is used.
 * - Multicast listener reports (MLDv2, RFC 3810), without which switches keep groups from us.
 *
 * It does not follow redirects, and does not forward packets. Any node of the link can send router advertisements and
 * answers for others: as with ARP, there is no protection against that.
 *
 * The parts of a stack share it, in an `ipv6_port`. An `ethernet_device` made with one does all of the work:
 *
 * @code
 * reloco::array<structo::net::ipv6_neighbor, 16> neighbors{};
 * structo::net::ipv6_port v6{mac, neighbors};
 * structo::hw::ethernet_device<1500, 8, true> eth{raw, clock, v6};
 * structo::hw::net_device_ref nic{eth};
 * structo::bootldr::netstack<1500, true> net{reactor, nic, cfg};
 * @endcode
 *
 * On its own, with `poll` on every tick and after `handle`:
 *
 * @code
 * while (const auto n = v6.poll(now_ms, frame))             // a complete Ethernet frame to send
 *   nic_send(frame.first(*n));
 * if (v6.handle(packet, now_ms)) continue;                  // neighbour discovery took it
 * const auto mac = v6.next_hop_mac(destination, now_ms);    // try_again: ask again after the next `handle`
 * @endcode
 */

#include "ethernet.hpp"
#include "icmpv6.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/cell.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/siphash.hpp>

#include <utility>

namespace structo::net {

/** @brief A lifetime without an end. */
inline constexpr std::uint32_t ipv6_forever = 0xFFFFFFFF;

struct ipv6_options {
  /** Of the interface identifiers of our addresses (RFC 7217): with a secret that nobody else has, they stay the same
   * on a network and tell nothing elsewhere. All zero: they are made from the MAC address. */
  reloco::siphash_key secret{};
  std::uint16_t mtu = 1500;          ///< Of the link; a router may announce less.
  std::uint8_t duplicate_probes = 1; ///< Asked before an address is used. 0: it is used at once.
  bool autoconfigure = true;         ///< Take routers, prefixes and addresses from router advertisements.
};

enum class ipv6_neighbor_state : std::uint8_t {
  free,
  incomplete, ///< Asked for, no answer yet.
  reachable,  ///< It answered lately.
  stale,      ///< It did once.
  delay,      ///< In use again: asked soon, if nothing is heard.
  probe,      ///< Being asked whether it is still there.
  fixed,      ///< Given by hand.
};

/** @brief A slot of the neighbour cache, whose memory the interface borrows. */
struct ipv6_neighbor {
  ipv6_neighbor_state state = ipv6_neighbor_state::free;
  std::uint8_t tries = 0;
  hw::net_mac_address mac{};
  ipv6_address address{};
  std::uint64_t at_ms = 0;   ///< When the state ends, or the next question is due.
  std::uint64_t used_ms = 0; ///< For the choice of a slot to take over.
};

enum class ipv6_address_state : std::uint8_t {
  free,
  tentative, ///< Being checked for a duplicate: not used yet.
  valid,
  duplicate, ///< Another node has it: never used.
};

/** @brief One of our addresses. */
struct ipv6_own_address {
  ipv6_address_state state = ipv6_address_state::free;
  ipv6_address address{};
  std::uint8_t prefix_length = 64;
  bool automatic = false;    ///< Made from a prefix; the link-local address is, too.
  std::uint8_t probes = 0;   ///< Sent so far.
  std::uint8_t attempts = 0; ///< Identifiers that turned out to be taken.
  std::uint64_t next_ms = 0;
  std::uint64_t preferred_until_ms = 0; ///< No new connections use it after that.
  std::uint64_t valid_until_ms = 0;
};

class RELOCO_POINTER ipv6_interface {
public:
  static constexpr std::size_t max_addresses = 6;
  static constexpr std::size_t max_groups = 4; ///< That `join` can add.
  static constexpr std::size_t max_routers = 3;
  static constexpr std::size_t max_prefixes = 6;
  static constexpr std::size_t max_dns_servers = 3;
  /** @brief The largest frame that `poll` writes: a report of all groups. */
  static constexpr std::size_t frame_size =
      ethernet_header_size + ipv6_header_size + 8 + icmpv6_header_size + 20 * (max_addresses + max_groups + 1);

  /** @param neighbors Memory of the neighbour cache: a slot for each node talked to at once, routers included. */
  ipv6_interface(const hw::net_mac_address &mac, span<ipv6_neighbor> neighbors RELOCO_LIFETIMEBOUND,
                 const ipv6_options &options = {}) noexcept
      : mac_(mac), neighbors_(neighbors), options_(options) {
    reset();
  }

  /** @brief Begins again, as after the cable was plugged in elsewhere: everything learned and every address given by
   * `add_address` is forgotten; groups and fixed neighbours stay. */
  void reset() noexcept {
    for (ipv6_neighbor &n : neighbors_)
      if (n.state != ipv6_neighbor_state::fixed)
        n = ipv6_neighbor{};
    addresses_ = {};
    routers_ = {};
    prefixes_ = {};
    dns_ = {};
    link_mtu_ = options_.mtu;
    hop_limit_ = 64;
    reachable_ms_ = 30'000;
    retransmit_ms_ = 1000;
    managed_ = other_ = advertised_ = false;
    answer_ = {};
    solicitations_ = 0;
    solicit_at_ms_ = now_ms_ + jitter(1000);
    own_address a;
    a.address = identified(ipv6_address{0xFE80, 0, 0, 0, 0, 0, 0, 0}, 0);
    a.automatic = true;
    a.preferred_until_ms = a.valid_until_ms = never;
    addresses_[0] = a;
    begin_checking(0);
  }

  // ---- what we are ----

  [[nodiscard]] const hw::net_mac_address &mac() const noexcept RELOCO_LIFETIMEBOUND { return mac_; }
  /** @brief Our addresses, in slots of which some may be free. */
  [[nodiscard]] span<const ipv6_own_address> addresses() const noexcept RELOCO_LIFETIMEBOUND {
    return addresses_.as_span();
  }
  /** @brief What became of address @p a; `free` if it is none of ours. */
  [[nodiscard]] ipv6_address_state state_of(const ipv6_address &a) const noexcept {
    const auto i = own_index(a);
    return i ? addresses_[*i].state : ipv6_address_state::free;
  }
  /** @brief The interface has an address that is good beyond the link. */
  [[nodiscard]] bool ready() const noexcept {
    for (const own_address &a : addresses_)
      if (a.state == ipv6_address_state::valid && !a.address.is_link_local())
        return true;
    return false;
  }
  /** @brief The link-local address, once it is checked. */
  [[nodiscard]] reloco::optional<ipv6_address> link_local() const noexcept {
    for (const own_address &a : addresses_)
      if (a.state == ipv6_address_state::valid && a.address.is_link_local())
        return a.address;
    return reloco::nullopt;
  }
  /** @brief Packets to @p dst are for us: one of our addresses, or a group we are in. */
  [[nodiscard]] bool accepts(const ipv6_address &dst) const noexcept {
    if (!dst.is_multicast())
      return state_of(dst) == ipv6_address_state::valid;
    if (dst == ipv6_all_nodes)
      return true;
    for (std::size_t i = 0; i < group_slots; ++i)
      if (const auto g = group_at(i); g && *g == dst)
        return true;
    return false;
  }
  /** @brief The address of ours to talk to @p dst from (RFC 6724, in short); nothing if there is none yet. */
  [[nodiscard]] reloco::optional<ipv6_address> source_for(const ipv6_address &dst) const noexcept {
    const bool local = dst.is_link_local() || (dst.is_multicast() && (dst.octets[1] & 0x0F) <= 2);
    reloco::optional<std::size_t> best;
    for (std::size_t i = 0; i < max_addresses; ++i) {
      const own_address &a = addresses_[i];
      if (a.state != ipv6_address_state::valid || a.address.is_link_local() != local)
        continue;
      if (a.address == dst)
        return a.address;
      if (best) {
        const own_address &b = addresses_[*best];
        const bool a_preferred = now_ms_ < a.preferred_until_ms;
        const bool b_preferred = now_ms_ < b.preferred_until_ms;
        if (a_preferred != b_preferred ? !a_preferred : a.address.common_bits(dst) <= b.address.common_bits(dst))
          continue;
      }
      best = i;
    }
    if (!best)
      return reloco::nullopt;
    return addresses_[*best].address;
  }

  /**
   * @brief Adds an address, given by hand or by DHCPv6, or renews the lifetimes of one that is there. With a
   * @p prefix_length below 128, others with the same prefix are on this link. `error::capacity_exceeded` if all slots
   * are taken, `error::invalid_argument` if it can be nobody's address.
   */
  [[nodiscard]] result<void> add_address(const ipv6_address &address, std::uint8_t prefix_length = 64,
                                         std::uint32_t preferred_s = ipv6_forever,
                                         std::uint32_t valid_s = ipv6_forever) noexcept {
    if (address.is_unspecified() || address.is_multicast() || address.is_loopback() || prefix_length > 128)
      return reloco::unexpected(error::invalid_argument);
    auto i = own_index(address);
    if (!i) {
      i = free_address();
      if (!i)
        return reloco::unexpected(error::capacity_exceeded);
      addresses_[*i].address = address;
      begin_checking(*i);
    }
    const std::uint64_t preferred = after(preferred_s);
    const std::uint64_t valid = after(valid_s);
    own_address &a = addresses_[*i];
    a.prefix_length = prefix_length;
    a.automatic = false;
    a.preferred_until_ms = preferred;
    a.valid_until_ms = valid;
    return {};
  }
  /** @brief Stops using an address; false if it is none of ours. */
  bool remove_address(const ipv6_address &address) noexcept {
    const auto i = own_index(address);
    if (!i)
      return false;
    addresses_[*i] = own_address{};
    return true;
  }
  /** @brief A default router given by hand, by its link-local address. */
  [[nodiscard]] result<void> add_router(const ipv6_address &address) noexcept {
    const auto i = router_slot(address);
    if (!i)
      return reloco::unexpected(error::capacity_exceeded);
    routers_[*i] = router{address, never, 0, false};
    return {};
  }
  /** @brief A neighbour that is never asked for. */
  [[nodiscard]] result<void> add_neighbor(const ipv6_address &address, const hw::net_mac_address &mac) noexcept {
    const auto i = neighbor_slot(address, true);
    if (!i)
      return reloco::unexpected(error::capacity_exceeded);
    ipv6_neighbor &n = neighbors_[*i];
    n = ipv6_neighbor{};
    n.state = ipv6_neighbor_state::fixed;
    n.address = address;
    n.mac = mac;
    return {};
  }
  /** @brief Listens to multicast group @p group, too. */
  [[nodiscard]] result<void> join(const ipv6_address &group) noexcept {
    if (!group.is_multicast())
      return reloco::unexpected(error::invalid_argument);
    for (ipv6_address &g : groups_) {
      if (g != group && !g.is_unspecified())
        continue;
      if (g != group) {
        g = group;
        report_soon();
      }
      return {};
    }
    return reloco::unexpected(error::capacity_exceeded);
  }

  // ---- what routers said ----

  [[nodiscard]] std::uint16_t mtu() const noexcept { return link_mtu_; }
  [[nodiscard]] std::uint8_t hop_limit() const noexcept { return hop_limit_; }
  /** @brief Addresses are to be had from DHCPv6. */
  [[nodiscard]] bool managed() const noexcept { return managed_; }
  /** @brief Other settings, as DNS servers, are to be had from DHCPv6. */
  [[nodiscard]] bool other_configuration() const noexcept { return other_; }
  /** @brief The DNS server number @p i, from 0. */
  [[nodiscard]] reloco::optional<ipv6_address> dns_server(std::size_t i) const noexcept {
    for (const dns_entry &d : dns_)
      if (now_ms_ < d.until_ms && i-- == 0)
        return d.address;
    return reloco::nullopt;
  }

  // ---- the work ----

  /**
   * @brief The Ethernet address to send packets for @p dst to: of the node, or of a router. `error::try_again` if it
   * is not known yet; `poll` asks for it. `error::host_unreachable` if there is no way to it.
   */
  [[nodiscard]] result<hw::net_mac_address> next_hop_mac(const ipv6_address &dst, std::uint64_t now) noexcept {
    now_ms_ = now;
    if (dst.is_multicast())
      return ipv6_multicast_mac(dst);
    ipv6_address hop = dst;
    if (!on_link(dst)) {
      const auto r = best_router();
      if (!r)
        return reloco::unexpected(error::host_unreachable);
      hop = routers_[*r].address;
    }
    auto i = neighbor_index(hop);
    if (!i) {
      i = neighbor_slot(hop, true);
      if (!i)
        return reloco::unexpected(error::capacity_exceeded);
      ipv6_neighbor &n = neighbors_[*i];
      n = ipv6_neighbor{};
      n.state = ipv6_neighbor_state::incomplete;
      n.address = hop;
      n.at_ms = now;
    }
    ipv6_neighbor &n = neighbors_[*i];
    n.used_ms = now;
    if (n.state == ipv6_neighbor_state::incomplete)
      return reloco::unexpected(error::try_again);
    if (n.state == ipv6_neighbor_state::stale || (n.state == ipv6_neighbor_state::reachable && now >= n.at_ms)) {
      n.state = ipv6_neighbor_state::delay;
      n.at_ms = now + delay_ms;
      n.tries = 0;
    }
    return n.mac;
  }

  /** @brief Takes a received packet if it belongs to neighbour discovery or multicast listeners: true, also if it was
   * nonsense. Other packets are the caller's. */
  bool handle(const ipv6_packet &p, std::uint64_t now) noexcept {
    now_ms_ = now;
    if (p.header.protocol != ip_proto_icmpv6 || p.payload.empty())
      return false;
    const std::uint8_t type = p.payload[0];
    if ((type < icmpv6_type::listener_query || type > icmpv6_type::redirect) && type != icmpv6_type::listener_report_v2)
      return false;
    const auto m = parse_icmpv6(p.payload, p.header.src, p.header.dst);
    if (!m || m->code != 0)
      return true;
    if (type == icmpv6_type::listener_query) {
      if (p.header.hop_limit == 1 && p.header.src.is_link_local())
        answer_query(*m);
      return true;
    }
    if (p.header.hop_limit != 255) // it has passed a router: not from this link
      return true;
    if (type == icmpv6_type::neighbor_solicitation)
      on_solicitation(p.header, *m);
    else if (type == icmpv6_type::neighbor_advertisement)
      on_advertisement(p.header, *m);
    else if (type == icmpv6_type::router_advertisement)
      on_router(p.header, *m);
    return true;
  }

  /** @brief The next Ethernet frame that is due at @p now, written to @p out, which has room for `frame_size` bytes:
   * its size. `error::try_again` if there is none. */
  [[nodiscard]] result<std::size_t> poll(std::uint64_t now, span<std::uint8_t> out) noexcept {
    now_ms_ = now;
    if (out.size() < frame_size)
      return reloco::unexpected(error::out_of_range);
    expire();
    if (answer_) {
      const answer a = *answer_;
      answer_.reset();
      return emit_advertisement(a, out);
    }
    if (reports_ != 0 && now >= report_at_ms_)
      return emit_report(out);
    for (own_address &a : addresses_) {
      if (a.state != ipv6_address_state::tentative || now < a.next_ms)
        continue;
      if (a.probes >= options_.duplicate_probes) {
        a.state = ipv6_address_state::valid;
        continue;
      }
      ++a.probes;
      a.next_ms = now + retransmit_ms_;
      const ipv6_address about = a.address;
      return emit_solicitation(ipv6_address{}, about, reloco::nullopt, out);
    }
    for (std::size_t i = 0; i < neighbors_.size(); ++i)
      if (const auto size = ask(i, out))
        return *size;
    if (options_.autoconfigure && !advertised_ && now >= solicit_at_ms_)
      return emit_router_solicitation(out);
    return reloco::unexpected(error::try_again);
  }

private:
  using own_address = ipv6_own_address;
  static constexpr std::uint64_t never = ~std::uint64_t{0};
  static constexpr std::uint64_t delay_ms = 5000;
  static constexpr std::uint8_t max_questions = 3;
  static constexpr std::uint8_t max_attempts = 3;
  static constexpr std::size_t group_slots = max_addresses + max_groups;

  struct router {
    ipv6_address address{};
    std::uint64_t until_ms = 0;
    std::int8_t preference = 0; ///< RFC 4191
    bool silent = false;        ///< It did not answer: others are tried first.
  };
  struct prefix {
    ipv6_address address{};
    std::uint8_t length = 0;
    std::uint64_t until_ms = 0;
  };
  struct dns_entry {
    ipv6_address address{};
    std::uint64_t until_ms = 0;
  };
  struct answer { // an advertisement to send
    ipv6_address about{};
    ipv6_address to{};
    hw::net_mac_address mac{};
    bool solicited = false;
  };

  // ---- time and chance ----

  [[nodiscard]] std::uint64_t after(std::uint32_t seconds) const noexcept {
    return seconds == ipv6_forever ? never : now_ms_ + std::uint64_t{seconds} * 1000;
  }
  // Spreads what many nodes would do at once after a power cut. It need not be hard to guess.
  [[nodiscard]] std::uint32_t jitter(std::uint32_t below) noexcept {
    reloco::siphash13_hasher h(options_.secret);
    for (const std::uint8_t b : mac_)
      h.write_u8(b);
    h.write_u64(now_ms_);
    h.write_u32(++chance_);
    return static_cast<std::uint32_t>(h.finish() % below);
  }

  // ---- addresses ----

  [[nodiscard]] reloco::optional<std::size_t> own_index(const ipv6_address &a) const noexcept {
    for (std::size_t i = 0; i < max_addresses; ++i)
      if (addresses_[i].state != ipv6_address_state::free && addresses_[i].address == a)
        return i;
    return reloco::nullopt;
  }
  [[nodiscard]] reloco::optional<std::size_t> free_address() const noexcept {
    for (std::size_t i = 0; i < max_addresses; ++i)
      if (addresses_[i].state == ipv6_address_state::free)
        return i;
    return reloco::nullopt;
  }
  [[nodiscard]] bool keyed() const noexcept { return (options_.secret.k0 | options_.secret.k1) != 0; }
  /** Our address with prefix @p net: the identifier of RFC 7217, or that of the MAC address. */
  [[nodiscard]] ipv6_address identified(const ipv6_address &net, std::uint8_t attempt) const noexcept {
    ipv6_address a = ipv6_from_mac(net, mac_);
    if (!keyed())
      return a;
    reloco::siphash24_hasher h(options_.secret);
    for (std::size_t i = 0; i < 8; ++i)
      h.write_u8(net.octets[i]);
    for (const std::uint8_t b : mac_)
      h.write_u8(b);
    h.write_u8(attempt);
    const std::uint64_t id = h.finish();
    for (std::size_t i = 0; i < 8; ++i)
      a.octets[8 + i] = static_cast<std::uint8_t>((id >> (8 * i)) & 0xFF);
    return a;
  }
  void begin_checking(std::size_t i) noexcept {
    const std::uint64_t at = now_ms_ + jitter(500);
    own_address &a = addresses_[i];
    a.state = options_.duplicate_probes == 0 ? ipv6_address_state::valid : ipv6_address_state::tentative;
    a.probes = 0;
    a.next_ms = at;
    report_soon();
  }
  /** Another node has it. */
  void taken(std::size_t i) noexcept {
    const own_address was = addresses_[i];
    if (!was.automatic || !keyed() || was.attempts >= max_attempts) {
      addresses_[i].state = ipv6_address_state::duplicate;
      return;
    }
    const auto attempt = static_cast<std::uint8_t>(was.attempts + 1);
    addresses_[i].address = identified(was.address, attempt);
    addresses_[i].attempts = attempt;
    begin_checking(i);
  }
  [[nodiscard]] bool on_link(const ipv6_address &a) const noexcept {
    if (a.is_link_local())
      return true;
    for (const prefix &p : prefixes_)
      if (now_ms_ < p.until_ms && a.matches(p.address, p.length))
        return true;
    for (const own_address &own : addresses_)
      if (own.state == ipv6_address_state::valid && !own.automatic && own.prefix_length < 128 &&
          a.matches(own.address, own.prefix_length))
        return true;
    return false;
  }
  void expire() noexcept {
    for (own_address &a : addresses_)
      if (a.state != ipv6_address_state::free && now_ms_ >= a.valid_until_ms)
        a = own_address{};
  }

  // ---- groups ----

  /** The group in slot @p i: those of our addresses, each once, then those that were joined. */
  [[nodiscard]] reloco::optional<ipv6_address> group_at(std::size_t i) const noexcept {
    if (i >= max_addresses) {
      const ipv6_address &g = groups_[i - max_addresses];
      return g.is_unspecified() ? reloco::nullopt : reloco::optional<ipv6_address>(g);
    }
    if (addresses_[i].state == ipv6_address_state::free || addresses_[i].state == ipv6_address_state::duplicate)
      return reloco::nullopt;
    const ipv6_address g = solicited_node_group(addresses_[i].address);
    for (std::size_t k = 0; k < i; ++k)
      if (addresses_[k].state != ipv6_address_state::free && addresses_[k].state != ipv6_address_state::duplicate &&
          solicited_node_group(addresses_[k].address) == g)
        return reloco::nullopt;
    return g;
  }
  void report_soon() noexcept {
    reports_ = 2; // one may get lost
    report_is_change_ = true;
    report_at_ms_ = now_ms_;
  }
  void answer_query(const icmpv6_message &m) noexcept {
    if (reports_ != 0)
      return;
    const std::uint32_t code = m.rest >> 16;
    // From 32768 on, it is a floating point number of three bits of exponent and twelve of mantissa.
    const std::uint32_t limit = code < 0x8000 ? code : ((code & 0xFFF) | 0x1000) << (((code >> 12) & 7) + 3);
    reports_ = 1;
    report_is_change_ = false;
    report_at_ms_ = now_ms_ + (limit == 0 ? 0 : jitter(limit < 10'000 ? limit : 10'000));
  }

  // ---- neighbours ----

  [[nodiscard]] reloco::optional<std::size_t> neighbor_index(const ipv6_address &a) const noexcept {
    for (std::size_t i = 0; i < neighbors_.size(); ++i)
      if (neighbors_[i].state != ipv6_neighbor_state::free && neighbors_[i].address == a)
        return i;
    return reloco::nullopt;
  }
  /** The slot of @p a, or one for it: a free one, or that of the neighbour that was unused for longest. Neighbours
   * nobody asked for (not @p wanted) only take the place of others like them. */
  [[nodiscard]] reloco::optional<std::size_t> neighbor_slot(const ipv6_address &a, bool wanted) const noexcept {
    if (const auto i = neighbor_index(a))
      return i;
    reloco::optional<std::size_t> best;
    for (std::size_t i = 0; i < neighbors_.size(); ++i) {
      const ipv6_neighbor &n = neighbors_[i];
      if (n.state == ipv6_neighbor_state::free)
        return i;
      if (n.state == ipv6_neighbor_state::fixed || (!wanted && n.state != ipv6_neighbor_state::stale))
        continue;
      if (!best || n.used_ms < neighbors_[*best].used_ms)
        best = i;
    }
    return best;
  }
  /** Somebody at @p mac says to be @p a, unasked. */
  void met(const ipv6_address &a, const hw::net_mac_address &mac) noexcept {
    const auto i = neighbor_slot(a, false);
    if (!i)
      return;
    ipv6_neighbor &n = neighbors_[*i];
    if (n.state == ipv6_neighbor_state::fixed)
      return;
    const bool known = n.state != ipv6_neighbor_state::free && n.address == a;
    if (known && n.state != ipv6_neighbor_state::incomplete && n.mac == mac)
      return;
    const std::uint64_t used = known ? n.used_ms : 0;
    n = ipv6_neighbor{};
    n.state = ipv6_neighbor_state::stale;
    n.address = a;
    n.mac = mac;
    n.used_ms = used;
  }
  void reached(std::size_t i) noexcept {
    const std::uint64_t until = now_ms_ + reachable_ms_ / 2 + jitter(reachable_ms_);
    ipv6_neighbor &n = neighbors_[i];
    n.state = ipv6_neighbor_state::reachable;
    n.at_ms = until;
    n.tries = 0;
    for (router &r : routers_)
      if (r.address == n.address)
        r.silent = false;
  }
  /** The question about neighbour @p i that is due, if one is. */
  [[nodiscard]] reloco::optional<result<std::size_t>> ask(std::size_t i, span<std::uint8_t> out) noexcept {
    ipv6_neighbor n = neighbors_[i];
    const bool asking = n.state == ipv6_neighbor_state::incomplete || n.state == ipv6_neighbor_state::probe;
    if ((!asking && n.state != ipv6_neighbor_state::delay) || now_ms_ < n.at_ms)
      return reloco::nullopt;
    const auto source = source_for(n.address);
    if (!source) // no address yet: it waits
      return reloco::nullopt;
    if (n.state == ipv6_neighbor_state::delay)
      n.state = ipv6_neighbor_state::probe;
    if (n.tries >= max_questions) {
      for (router &r : routers_)
        if (r.address == n.address)
          r.silent = true;
      neighbors_[i] = ipv6_neighbor{};
      return reloco::nullopt;
    }
    ++n.tries;
    n.at_ms = now_ms_ + retransmit_ms_;
    neighbors_[i] = n;
    if (n.state == ipv6_neighbor_state::probe)
      return emit_solicitation(*source, n.address, n.mac, out);
    return emit_solicitation(*source, n.address, reloco::nullopt, out);
  }

  // ---- routers ----

  [[nodiscard]] reloco::optional<std::size_t> router_slot(const ipv6_address &a) const noexcept {
    reloco::optional<std::size_t> free;
    for (std::size_t i = 0; i < max_routers; ++i) {
      if (now_ms_ < routers_[i].until_ms && routers_[i].address == a)
        return i;
      if (!free && now_ms_ >= routers_[i].until_ms)
        free = i;
    }
    return free;
  }
  [[nodiscard]] reloco::optional<std::size_t> best_router() const noexcept {
    reloco::optional<std::size_t> best;
    for (std::size_t i = 0; i < max_routers; ++i) {
      const router &r = routers_[i];
      if (now_ms_ >= r.until_ms)
        continue;
      if (best) {
        const router &b = routers_[*best];
        if (r.silent != b.silent ? r.silent : r.preference <= b.preference)
          continue;
      }
      best = i;
    }
    return best;
  }

  // ---- messages that come ----

  [[nodiscard]] static ipv6_address address_at(span<const std::uint8_t> d, std::size_t at) noexcept {
    ipv6_address a;
    a.octets.as_span().copy_from(d.subspan(at, 16));
    return a;
  }
  [[nodiscard]] static std::uint32_t be32(span<const std::uint8_t> d, std::size_t at) noexcept {
    return (std::uint32_t{d[at]} << 24) | (std::uint32_t{d[at + 1]} << 16) | (std::uint32_t{d[at + 2]} << 8) |
           d[at + 3];
  }

  void on_solicitation(const ipv6_header &h, const icmpv6_message &m) noexcept {
    if (m.body.size() < 16)
      return;
    const ipv6_address target = address_at(m.body, 0);
    const nd_options options(m.body.subspan(16));
    const auto mac = options.link_address(nd_option_type::source_link_address);
    const bool checking = h.src.is_unspecified(); // whether the address is free
    if (!options.valid() || target.is_multicast() || (checking && (mac || h.dst != solicited_node_group(target))))
      return;
    const auto i = own_index(target);
    if (!i)
      return;
    const own_address own = addresses_[*i];
    if (own.state == ipv6_address_state::tentative) {
      if (checking && own.probes != 0) // two nodes want it at the same time: neither gets it
        taken(*i);
      return;
    }
    if (own.state != ipv6_address_state::valid)
      return;
    if (checking) {
      answer_ = answer{target, ipv6_all_nodes, ipv6_multicast_mac(ipv6_all_nodes), false};
      return;
    }
    if (mac)
      met(h.src, *mac);
    const auto known = neighbor_index(h.src);
    const bool found = known && neighbors_[*known].state != ipv6_neighbor_state::incomplete;
    if (mac || found)
      answer_ = answer{target, h.src, mac ? *mac : neighbors_[*known].mac, true};
  }

  void on_advertisement(const ipv6_header &h, const icmpv6_message &m) noexcept {
    if (m.body.size() < 16)
      return;
    const ipv6_address target = address_at(m.body, 0);
    const nd_options options(m.body.subspan(16));
    const bool is_router = (m.rest & 0x80000000U) != 0;
    const bool solicited = (m.rest & 0x40000000U) != 0;
    const bool overrides = (m.rest & 0x20000000U) != 0;
    if (!options.valid() || target.is_multicast() || (solicited && h.dst.is_multicast()))
      return;
    if (const auto i = own_index(target)) {
      if (addresses_[*i].state == ipv6_address_state::tentative)
        taken(*i);
      return; // one we use: it is the other node that has to give it up
    }
    const auto i = neighbor_index(target);
    if (!i || neighbors_[*i].state == ipv6_neighbor_state::fixed)
      return;
    ipv6_neighbor &n = neighbors_[*i];
    const auto mac = options.link_address(nd_option_type::target_link_address);
    if (n.state == ipv6_neighbor_state::incomplete) {
      if (!mac)
        return;
      n.mac = *mac;
      n.state = ipv6_neighbor_state::stale;
    } else if (mac && *mac != n.mac) {
      if (!overrides) {
        if (n.state == ipv6_neighbor_state::reachable)
          n.state = ipv6_neighbor_state::stale;
        return;
      }
      n.mac = *mac;
      n.state = ipv6_neighbor_state::stale;
    }
    if (solicited)
      reached(*i);
    if (!is_router)
      for (router &r : routers_) // it is one no more
        if (r.address == target && r.until_ms != never)
          r = router{};
  }

  void on_router(const ipv6_header &h, const icmpv6_message &m) noexcept {
    if (!options_.autoconfigure || m.body.size() < 8 || !h.src.is_link_local())
      return;
    nd_options options(m.body.subspan(8));
    if (!options.valid())
      return;
    advertised_ = true;
    if (const std::uint32_t limit = m.rest >> 24; limit != 0)
      hop_limit_ = static_cast<std::uint8_t>(limit);
    managed_ = (m.rest & 0x00800000U) != 0;
    other_ = (m.rest & 0x00400000U) != 0;
    if (const std::uint32_t ms = be32(m.body, 0); ms != 0 && ms <= 3'600'000)
      reachable_ms_ = ms;
    if (const std::uint32_t ms = be32(m.body, 4); ms >= 100 && ms <= 60'000)
      retransmit_ms_ = ms;
    if (const auto mac = options.link_address(nd_option_type::source_link_address))
      met(h.src, *mac);
    const std::uint32_t lifetime = m.rest & 0xFFFF;
    if (const auto i = router_slot(h.src); i && routers_[*i].until_ms != never) {
      const std::uint32_t preference = (m.rest >> 19) & 3; // 1: high, 0: medium, 3: low
      routers_[*i] = lifetime == 0
                         ? router{}
                         : router{h.src, after(lifetime),
                                  static_cast<std::int8_t>(preference == 1 ? 1 : (preference == 3 ? -1 : 0)), false};
    }
    while (const auto o = options.next()) {
      if (o->type == nd_option_type::prefix_information && o->bytes.size() == 32)
        on_prefix(o->bytes);
      else if (o->type == nd_option_type::mtu && o->bytes.size() == 8)
        on_mtu(be32(o->bytes, 4));
      else if (o->type == nd_option_type::dns_servers && o->bytes.size() >= 24)
        for (std::size_t at = 8; at + 16 <= o->bytes.size(); at += 16)
          on_dns(address_at(o->bytes, at), be32(o->bytes, 4));
    }
  }
  void on_mtu(std::uint32_t mtu) noexcept {
    if (mtu >= ipv6_min_mtu && mtu <= options_.mtu)
      link_mtu_ = static_cast<std::uint16_t>(mtu);
  }
  void on_dns(const ipv6_address &a, std::uint32_t lifetime) noexcept {
    reloco::optional<std::size_t> slot;
    for (std::size_t i = 0; i < max_dns_servers; ++i) {
      if (now_ms_ < dns_[i].until_ms && dns_[i].address == a) {
        slot = i;
        break;
      }
      if (!slot && now_ms_ >= dns_[i].until_ms)
        slot = i;
    }
    if (slot)
      dns_[*slot] = lifetime == 0 ? dns_entry{} : dns_entry{a, after(lifetime)};
  }
  void on_prefix(span<const std::uint8_t> o) noexcept {
    const std::uint8_t length = o[2];
    const std::uint8_t flags = o[3];
    const std::uint32_t valid = be32(o, 4);
    const std::uint32_t preferred = be32(o, 8);
    ipv6_address p = address_at(o, 16);
    if (length > 128 || p.is_link_local() || p.is_multicast() || preferred > valid)
      return;
    for (std::size_t bit = length; bit < 128; ++bit)
      p.octets[bit / 8] &= static_cast<std::uint8_t>(~(0x80U >> (bit % 8)));
    if ((flags & 0x80) != 0) {
      reloco::optional<std::size_t> slot;
      for (std::size_t i = 0; i < max_prefixes; ++i) {
        if (now_ms_ < prefixes_[i].until_ms && prefixes_[i].address == p && prefixes_[i].length == length) {
          slot = i;
          break;
        }
        if (!slot && now_ms_ >= prefixes_[i].until_ms)
          slot = i;
      }
      if (slot)
        prefixes_[*slot] = valid == 0 ? prefix{} : prefix{p, length, after(valid)};
    }
    if ((flags & 0x40) != 0 && length == 64)
      autoconfigure(p, preferred, valid);
  }
  void autoconfigure(const ipv6_address &p, std::uint32_t preferred, std::uint32_t valid) noexcept {
    const std::uint64_t preferred_until = after(preferred);
    const std::uint64_t valid_until = after(valid);
    // Nobody can end an address at once with a forged advertisement: two hours are left (RFC 4862, 5.5.3).
    const std::uint64_t in_two_hours = after(7200);
    for (own_address &a : addresses_) {
      if (a.state == ipv6_address_state::free || !a.automatic || !a.address.matches(p, 64))
        continue;
      a.preferred_until_ms = preferred_until;
      if (valid_until > in_two_hours || valid_until > a.valid_until_ms)
        a.valid_until_ms = valid_until;
      else if (a.valid_until_ms > in_two_hours)
        a.valid_until_ms = in_two_hours;
      return;
    }
    const auto i = free_address();
    if (valid == 0 || !i)
      return;
    own_address a;
    a.address = identified(p, 0);
    a.automatic = true;
    a.preferred_until_ms = preferred_until;
    a.valid_until_ms = valid_until;
    addresses_[*i] = a;
    begin_checking(*i);
  }

  // ---- messages that go: each into its place in the frame, then the headers around it ----

  static constexpr std::size_t message_at = ethernet_header_size + ipv6_header_size;

  [[nodiscard]] result<std::size_t> emit(std::uint8_t type, std::uint32_t rest, std::size_t body, std::size_t options,
                                         const ipv6_address &src, const ipv6_address &dst,
                                         const hw::net_mac_address &mac, span<std::uint8_t> out) const noexcept {
    span<std::uint8_t> packet = out.subspan(ethernet_header_size);
    RELOCO_ASSIGN_OR_RETURN(const std::size_t message, build_icmpv6(type, 0, rest, body, src, dst,
                                                                    packet.subspan(ipv6_header_size).subspan(options)));
    ipv6_header h;
    h.protocol = options == 0 ? ip_proto_icmpv6 : ip_proto_hop_by_hop;
    h.hop_limit = options == 0 ? 255 : 1;
    h.src = src;
    h.dst = dst;
    RELOCO_ASSIGN_OR_RETURN(const std::size_t size, build_ipv6_header(h, options + message, packet));
    RELOCO_RETURN_IF_ERROR(build_ethernet(mac, mac_, ipv6_ethertype, {}, out));
    return ethernet_header_size + size;
  }
  /** An option with our Ethernet address, at @p at of the body. */
  std::size_t put_mac(span<std::uint8_t> body, std::size_t at, std::uint8_t type) const noexcept {
    body[at] = type;
    body[at + 1] = 1;
    body.subspan(at).subspan(2, 6).copy_from(mac_.as_span());
    return at + 8;
  }
  [[nodiscard]] result<std::size_t> emit_advertisement(const answer &a, span<std::uint8_t> out) const noexcept {
    span<std::uint8_t> body = out.subspan(message_at + icmpv6_header_size);
    body.first(16).copy_from(a.about.octets.as_span());
    const std::size_t size = put_mac(body, 16, nd_option_type::target_link_address);
    return emit(icmpv6_type::neighbor_advertisement, a.solicited ? 0x60000000U : 0x20000000U, size, 0, a.about, a.to,
                a.mac, out);
  }
  /** Who has @p target? To its group, or to @p mac if we know it and only want to hear whether it is still there. */
  [[nodiscard]] result<std::size_t> emit_solicitation(const ipv6_address &src, const ipv6_address &target,
                                                      const reloco::optional<hw::net_mac_address> &mac,
                                                      span<std::uint8_t> out) const noexcept {
    span<std::uint8_t> body = out.subspan(message_at + icmpv6_header_size);
    body.first(16).copy_from(target.octets.as_span());
    const std::size_t size = src.is_unspecified() ? 16 : put_mac(body, 16, nd_option_type::source_link_address);
    const ipv6_address dst = mac ? target : solicited_node_group(target);
    return emit(icmpv6_type::neighbor_solicitation, 0, size, 0, src, dst, mac ? *mac : ipv6_multicast_mac(dst), out);
  }
  [[nodiscard]] result<std::size_t> emit_router_solicitation(span<std::uint8_t> out) noexcept {
    // Three times, four seconds apart, then ever less often (RFC 7559).
    const std::uint32_t shift = solicitations_ < 3 ? 0U : solicitations_ - 2U;
    const std::uint64_t wait = std::uint64_t{4000} << shift;
    solicit_at_ms_ = now_ms_ + (wait < 3'600'000 ? wait : 3'600'000) + jitter(400);
    if (solicitations_ < 12)
      ++solicitations_;
    const ipv6_address src = link_local().value_or(ipv6_address{});
    span<std::uint8_t> body = out.subspan(message_at + icmpv6_header_size);
    const std::size_t size = src.is_unspecified() ? 0 : put_mac(body, 0, nd_option_type::source_link_address);
    return emit(icmpv6_type::router_solicitation, 0, size, 0, src, ipv6_all_routers,
                ipv6_multicast_mac(ipv6_all_routers), out);
  }
  [[nodiscard]] result<std::size_t> emit_report(span<std::uint8_t> out) noexcept {
    --reports_;
    report_at_ms_ = now_ms_ + 100 + jitter(900);
    // Routers and switches look at packets with this option even if they are not for them.
    constexpr reloco::array<std::uint8_t, 8> router_alert{ip_proto_icmpv6, 0, 5, 2, 0, 0, 1, 0};
    out.subspan(message_at, router_alert.size()).copy_from(router_alert.as_span());
    span<std::uint8_t> body = out.subspan(message_at + router_alert.size() + icmpv6_header_size);
    std::uint32_t count = 0;
    std::size_t size = 0;
    for (std::size_t i = 0; i < group_slots; ++i) {
      const auto g = group_at(i);
      if (!g)
        continue;
      body[size] = report_is_change_ ? 4 : 2; // "I now listen to all that is sent there", or still
      body[size + 1] = body[size + 2] = body[size + 3] = 0;
      body.subspan(size + 4, 16).copy_from(g->octets.as_span());
      size += 20;
      ++count;
    }
    constexpr ipv6_address routers{0xFF02, 0, 0, 0, 0, 0, 0, 0x16};
    return emit(icmpv6_type::listener_report_v2, count, size, router_alert.size(),
                link_local().value_or(ipv6_address{}), routers, ipv6_multicast_mac(routers), out);
  }

  hw::net_mac_address mac_;
  span<ipv6_neighbor> neighbors_;
  ipv6_options options_;
  reloco::array<own_address, max_addresses> addresses_{};
  reloco::array<ipv6_address, max_groups> groups_{};
  reloco::array<router, max_routers> routers_{};
  reloco::array<prefix, max_prefixes> prefixes_{};
  reloco::array<dns_entry, max_dns_servers> dns_{};
  reloco::optional<answer> answer_{};
  std::uint64_t now_ms_ = 0; ///< Of the last call.
  std::uint64_t solicit_at_ms_ = 0;
  std::uint64_t report_at_ms_ = 0;
  std::uint32_t reachable_ms_ = 30'000;
  std::uint32_t retransmit_ms_ = 1000;
  std::uint32_t chance_ = 0;
  std::uint16_t link_mtu_ = 1500;
  std::uint8_t hop_limit_ = 64;
  std::uint8_t solicitations_ = 0;
  std::uint8_t reports_ = 0;
  bool report_is_change_ = false;
  bool managed_ = false;
  bool other_ = false;
  bool advertised_ = false; ///< A router has spoken.
};

/** @brief An `ipv6_interface` that the device, the stack and the program share: each borrows it for a moment (Rust's
 * `RefCell`). Do not hold a borrow while waiting. */
class RELOCO_POINTER ipv6_port {
public:
  ipv6_port(const hw::net_mac_address &mac, span<ipv6_neighbor> neighbors RELOCO_LIFETIMEBOUND,
            const ipv6_options &options = {}) noexcept
      : cell_(std::in_place, mac, neighbors, options) {}

  [[nodiscard]] auto borrow() const noexcept RELOCO_LIFETIMEBOUND { return cell_.borrow(); }
  [[nodiscard]] auto borrow_mut() const noexcept RELOCO_LIFETIMEBOUND { return cell_.borrow_mut(); }

private:
  reloco::ref_cell<ipv6_interface> cell_;
};

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
