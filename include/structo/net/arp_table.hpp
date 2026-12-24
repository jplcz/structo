// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file arp_table.hpp
 * @brief `structo::net::arp_table<N>`: sans-IO ARP cache + resolver for an
 * Ethernet interface. C++20 only.
 *
 * It answers requests for the local address, learns mappings from replies
 * (and from requests aimed at us), and resolves next-hop addresses on demand:
 * `lookup()` returns the MAC if cached, otherwise queues an ARP request and
 * reports `error::try_again`. Requests are repeated every 1 s up to 3 times,
 * then the entry is dropped (the next `lookup()` starts over). Learned entries
 * expire after 60 s. Static entries never expire.
 *
 * No clock is built in: the caller supplies a monotonic millisecond time.
 * Frame I/O is also the caller's job: wrap `poll()` output into an Ethernet
 * frame (ethertype `arp_ethertype`, destination `tx.dst_mac`) and feed received
 * ARP payloads to `handle()`.
 *
 * @code
 * structo::net::arp_table<8> arp{mac, {10, 0, 0, 2}};  // our MAC and IPv4 address; 8 cache slots
 *
 * // Receive path: payload of a frame with ethertype 0x0806.
 * arp.handle(payload, now_ms());
 *
 * // Transmit path: need the MAC for the next hop before sending an IP packet.
 * auto next_hop_mac = arp.lookup({10, 0, 0, 1}, now_ms());
 * if (!next_hop_mac) { // try_again: a request is queued; retry the send later
 * }
 *
 * // Main loop: emit queued replies/requests/retries.
 * if (auto tx = arp.poll(now_ms()))
 *   send_ethernet(tx->dst_mac, structo::net::arp_ethertype, tx->payload); // payload valid until next poll()
 * @endcode
 */

#include "arp.hpp"

#include <reloco/optional.hpp>

#if RELOCO_HAS_COROUTINES

namespace structo::net {

/** @brief One outgoing ARP message and the Ethernet destination to put it in. */
struct RELOCO_POINTER arp_tx {
  hw::net_mac_address dst_mac{};
  span<const std::uint8_t> payload;
};

template <std::size_t N = 8> class arp_table {
  static_assert(N > 0, "arp_table needs at least one slot");

public:
  static constexpr std::uint64_t entry_ttl_ms = 60000;
  static constexpr std::uint64_t retry_interval_ms = 1000;
  static constexpr unsigned max_requests = 3;

  arp_table(const hw::net_mac_address &mac, const ipv4_address &local) noexcept : mac_(mac), local_(local) {}

  void set_address(const ipv4_address &local) noexcept { local_ = local; }
  [[nodiscard]] const ipv4_address &address() const & noexcept RELOCO_LIFETIMEBOUND { return local_; }

  [[nodiscard]] const ipv4_address &address() const && = delete;

  /** @brief Queues a gratuitous ARP announcing our address (e.g. after DHCP binds). */
  void announce() noexcept { announce_ = true; }

  /** @brief Pins `ip` -> `mac`; `error::out_of_range` if the table is full of static entries. */
  [[nodiscard]] result<void> add_static(const ipv4_address &ip, const hw::net_mac_address &mac) noexcept {
    reloco::optional<std::size_t> i = find(ip);
    if (!i)
      i = victim();
    if (!i)
      return reloco::unexpected(error::out_of_range);
    entry &e = table_[*i];
    e = entry{};
    e.state = slot::fixed;
    e.ip = ip;
    e.mac = mac;
    return {};
  }

  /** @brief Cached MAC for `ip`, or `error::try_again` after queueing a request if it is unknown. */
  [[nodiscard]] result<hw::net_mac_address> lookup(const ipv4_address &ip, std::uint64_t now_ms) noexcept {
    reloco::optional<std::size_t> i = find(ip);
    if (i) {
      const entry &known = table_[*i];
      if (known.state == slot::pending)
        return reloco::unexpected(error::try_again);
      if (known.state == slot::fixed || now_ms < known.expires_ms)
        return known.mac;
    } else {
      i = victim();
    }
    if (!i)
      return reloco::unexpected(error::out_of_range);
    entry &e = table_[*i];
    e = entry{};
    e.state = slot::pending;
    e.ip = ip;
    e.next_tx_ms = now_ms; // poll() sends the first request immediately
    return reloco::unexpected(error::try_again);
  }

  /** @brief Processes a received ARP payload; false if it was malformed. */
  bool handle(span<const std::uint8_t> payload, std::uint64_t now_ms) noexcept {
    auto p = parse_arp(payload);
    if (!p)
      return false;
    if (p->sender_ip.is_unspecified() || p->sender_ip.is_broadcast())
      return true; // probes / garbage: nothing to learn
    const bool for_us = p->target_ip == local_ && !local_.is_unspecified();
    // RFC 826: refresh an existing entry; create one only if the packet is addressed to us.
    reloco::optional<std::size_t> i = find(p->sender_ip);
    if (!i && for_us)
      i = victim();
    if (i && table_[*i].state != slot::fixed) {
      entry &e = table_[*i];
      e.state = slot::learned;
      e.ip = p->sender_ip;
      e.mac = p->sender_mac;
      e.expires_ms = now_ms + entry_ttl_ms;
    }
    if (for_us && p->op == arp_request) {
      reply_pending_ = true;
      reply_to_mac_ = p->sender_mac;
      reply_to_ip_ = p->sender_ip;
    }
    return true;
  }

  /** @brief Next message due at `now_ms` (reply, announcement or request), else `error::try_again`. */
  [[nodiscard]] result<arp_tx> poll(std::uint64_t now_ms) noexcept RELOCO_LIFETIMEBOUND {
    arp_packet p;
    arp_tx tx{};
    if (reply_pending_) {
      reply_pending_ = false;
      p = {arp_reply, mac_, local_, reply_to_mac_, reply_to_ip_};
      tx.dst_mac = reply_to_mac_;
    } else if (announce_ && !local_.is_unspecified()) {
      announce_ = false;
      p = {arp_request, mac_, local_, {}, local_};
      tx.dst_mac = broadcast_mac;
    } else {
      reloco::optional<std::size_t> due;
      for (std::size_t i = 0; i < N && !due; ++i) {
        entry &e = table_[i];
        if (e.state == slot::pending && now_ms >= e.next_tx_ms) {
          if (e.requests >= max_requests)
            e = entry{}; // gave up
          else
            due = i;
        }
      }
      if (!due || local_.is_unspecified())
        return reloco::unexpected(error::try_again);
      entry &e = table_[*due];
      ++e.requests;
      e.next_tx_ms = now_ms + retry_interval_ms;
      p = {arp_request, mac_, local_, {}, e.ip};
      tx.dst_mac = broadcast_mac;
    }
    auto n = build_arp(p, span<std::uint8_t>(out_));
    if (!n)
      return reloco::unexpected(n.error());
    tx.payload = span<const std::uint8_t>(out_.as_span()).first(*n);
    return tx;
  }

private:
  enum class slot : std::uint8_t { free, pending, learned, fixed };
  struct entry {
    slot state = slot::free;
    ipv4_address ip;
    hw::net_mac_address mac{};
    std::uint64_t expires_ms = 0;
    std::uint64_t next_tx_ms = 0;
    unsigned requests = 0;
  };

  static constexpr hw::net_mac_address broadcast_mac{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

  // The slot holding `ip`, by index (Rust: positions, not `&mut` entries, so a miss can go on to `victim()`).
  [[nodiscard]] reloco::optional<std::size_t> find(const ipv4_address &ip) const noexcept {
    for (std::size_t i = 0; i < N; ++i)
      if (table_[i].state != slot::free && table_[i].ip == ip)
        return i;
    return reloco::nullopt;
  }

  // A free slot, else the learned/pending entry closest to expiry (never a static one).
  [[nodiscard]] reloco::optional<std::size_t> victim() const noexcept {
    reloco::optional<std::size_t> best;
    for (std::size_t i = 0; i < N; ++i) {
      const entry &e = table_[i];
      if (e.state == slot::free)
        return i;
      if (e.state == slot::fixed)
        continue;
      if (!best || (e.state == slot::learned && e.expires_ms < table_[*best].expires_ms) ||
          (table_[*best].state == slot::pending && e.state == slot::learned))
        best = i;
    }
    return best;
  }

  hw::net_mac_address mac_;
  ipv4_address local_;
  reloco::array<entry, N> table_{};
  reloco::array<std::uint8_t, arp_packet_size> out_{};
  bool reply_pending_ = false;
  bool announce_ = false;
  hw::net_mac_address reply_to_mac_{};
  ipv4_address reply_to_ip_;
};

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
