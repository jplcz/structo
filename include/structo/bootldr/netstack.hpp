// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file netstack.hpp
 * @brief `structo::bootldr::netstack<Mtu>`: the bootloader's network stack
 * running as two tasks on the boot loader's reactor (`bootldr/reactor.hpp`;
 * it only does work when the reactor gives it a turn). C++20 only.
 *
 * @warning Not meant for production devices: no authentication/encryption or
 * hardening against hostile peers. For controlled test environments, CI and
 * development only.
 *
 * What it does today: owns an `ipv4_node` over a `hw::net_device_ref`,
 * applies a static address or runs a DHCP client, answers ICMP echo (ping),
 * and queues UDP datagrams on bound `udp_socket`s (see `udp_socket.hpp`;
 * sockets are owned by the client and use heap memory). Everything else goes
 * to `set_packet_handler()` or is counted as dropped. TCP connections and
 * listeners are in `tcp_socket.hpp`.
 *
 * Tasks (frames come from `reloco::default_allocator()`):
 * - *rx*: loops on `ipv4_node::receive()`, feeds DHCP, passes the rest to the
 *   packet handler (or drops it). Receive errors back off for
 *   `error_backoff_ms` so a faulty link cannot starve other tasks.
 * - *tcp*: sends what the TCP connections have to send, and runs their timers.
 * - *timer*: every `tick_ms` lets the DHCP client retransmit/renew.
 *
 * The stack holds the one handle to the device and reaches its services through it: a `polled_net_device` is
 * polled every round of the reactor, an `ethernet_device` gets the address in use and its ARP upkeep on each tick,
 * and a PPP link's negotiated address is applied (see `net_device_traits`). Nothing else keeps a reference to the
 * device, as Rust lends a `&mut` once.
 *
 * @code
 * structo::hw::slip_device<1006> slip{uart};
 * structo::hw::polled_net_device<decltype(slip)> pnd{slip};
 * structo::hw::net_device_ref nic{pnd};
 *
 * structo::bootldr::reactor r;          // the build's reactor (bare_metal_platform on a board)
 * (void)r.open();
 *
 * structo::bootldr::netstack_config cfg;
 * cfg.dhcp = true;                       // learn the address; or set cfg.static_ip for a fixed one
 * cfg.xid_seed = hw_random();            // makes DHCP transaction ids device-unique
 *
 * structo::bootldr::netstack<1006> net{r, nic, cfg}; // 1006 = max IP datagram size (SLIP MTU)
 * net.start();                           // spawn the rx and timer tasks; pnd is polled every round
 *
 * // Other tasks may wait for the address before using the network.
 * reloco::local_task<void> app(const structo::bootldr::reactor &r, structo::bootldr::netstack<1006> &n) {
 *   while (!n.ready())
 *     co_await co_await reloco::io::sleep_for(r, reloco::duration::from_millis(100));
 * }
 *
 * (void)r.run();
 * @endcode
 */

#include "reactor.hpp"
#include "tcp_socket.hpp"
#include "udp_socket.hpp"
#include <reloco/cell.hpp>
#include <reloco/inplace_function.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional_ref.hpp>

#include "../hw/ethernet_device.hpp"
#include "../hw/polled_net_device.hpp"
#include "../net/dhcp_client.hpp"
#include "../net/ipv4_node.hpp"
#include "../net/ppp.hpp"

#if RELOCO_HAS_COROUTINES

namespace structo::bootldr {

/** @brief Static configuration of a `netstack`. */
struct netstack_config {
  net::ipv4_config static_ip{};        ///< Applied at construction when it has an address.
  bool dhcp = false;                   ///< Run a DHCP client (it overrides `static_ip` once bound).
  hw::net_mac_address mac{};           ///< Used by DHCP; all zero = ask the device, else a built-in local one.
  std::uint32_t xid_seed = 1;          ///< DHCP transaction id seed.
  std::uint32_t tick_ms = 100;         ///< Period of the timer task.
  std::uint32_t error_backoff_ms = 50; ///< Pause after a failed receive.
  tcp_options tcp{};                   ///< Of all TCP connections.
};

/** @brief Counters kept by `netstack`. */
struct netstack_stats {
  std::uint32_t rx_dropped = 0; ///< Datagrams nobody handled.
  std::uint32_t rx_handled = 0; ///< Datagrams consumed by DHCP or the packet handler.
  std::uint32_t rx_errors = 0;  ///< Failed receives.
  std::uint32_t tx_errors = 0;  ///< Failed DHCP transmissions.
};

/**
 * @brief Handler for IPv4 datagrams the stack does not process itself; the packet is valid only during the call. It
 * may keep borrows (of a counter, a log ...), which then outlive the stack's tasks.
 */
using packet_handler = reloco::inplace_function<void(const net::ipv4_packet &), 4 * sizeof(void *)>;

/**
 * @brief The stack: the rx and timer tasks and every socket share it (Rust's `&NetStack` with cells inside), so its
 * operations take `const` once it runs.
 */
template <std::size_t Mtu = 1006> class RELOCO_OWNER netstack final : public tcp_demux {
  static_assert(Mtu >= 100, "no room for a TCP segment");

public:
  /** @param alloc Heap of the sockets' queues and send buffers. */
  netstack(const reactor &r RELOCO_LIFETIMEBOUND, hw::net_device_ref dev RELOCO_LIFETIMEBOUND,
           const netstack_config &cfg = {},
           reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND = reloco::default_allocator()) noexcept
      : tcp_demux(r, alloc, cfg.tcp, Mtu), cfg_(cfg), ip_(dev, cfg.static_ip),
        dhcp_(net::dhcp_client(resolve_mac(dev, cfg), cfg.xid_seed)), rx_(r), tick_(r), tcp_(r) {}
  netstack(const netstack &) = delete;
  netstack &operator=(const netstack &) = delete;
  ~netstack() = default; // the task handles, declared last, end the tasks first

  /** @brief Spawns its tasks, and polls a polled device every reactor round. `error::invalid_state` if
   * already started. */
  [[nodiscard]] reloco::result<void> start() noexcept {
    if (rx_.running() || tick_.running() || tcp_.running())
      return reloco::unexpected(reloco::error::invalid_state);
    if (const hw::net_device_ref dev = ip_.device(); dev.pollable()) {
      poller_.on_poll([dev]() noexcept { dev.poll(); });
      poller_.start(io());
    }
    // The tasks share the stack they live in (Rust: tasks of a pinned `LocalSet` field borrowing its owner): the
    // stack does not move (it is neither copyable nor movable), and the handles, declared last, end the tasks before
    // the state they use goes.
    reloco::optional<const netstack &> self;
    RELOCO_UNSAFE("a pinned owner of its tasks: the task handles end them before the stack's other members go") {
      self = reloco::unsafe_unbound(reloco::optional<const netstack &>(*this));
    }
    if (auto rx = rx_.spawn(rx_loop(*self)); !rx)
      return reloco::unexpected(rx.error());
    if (auto tick = tick_.spawn(timer_loop(*self)); !tick) {
      rx_.abort_now();
      return reloco::unexpected(tick.error());
    }
    if (auto tcp = tcp_.spawn(run_tcp(*self)); !tcp) {
      rx_.abort_now();
      tick_.abort_now();
      return reloco::unexpected(tcp.error());
    }
    return {};
  }

  /** @brief Ends the tasks at once (also done by the destructor). Not from inside them. */
  void stop() noexcept {
    rx_.abort_now();
    tick_.abort_now();
    tcp_.abort_now();
    (void)poller_.stop();
  }

  [[nodiscard]] bool running() const noexcept { return rx_.running() && tick_.running() && tcp_.running(); }
  /** @brief True once the node has an address (static or leased). */
  [[nodiscard]] bool ready() const noexcept { return ip_.configured(); }
  [[nodiscard]] net::ipv4_config config() const noexcept { return ip_.config(); }
  [[nodiscard]] netstack_stats stats() const noexcept { return stats_.get(); }
  [[nodiscard]] net::dhcp_state dhcp_state() const noexcept {
    const auto dhcp = dhcp_.borrow();
    return dhcp->state();
  }
  /** @brief The IPv4 endpoint, for future protocol layers. */
  [[nodiscard]] const net::ipv4_node<Mtu> &ip() const & noexcept RELOCO_LIFETIMEBOUND { return ip_; }

  /** @brief Receives every datagram that is not DHCP, ICMP echo, TCP or UDP for a bound `udp_socket` (an empty handler
   * drops them). */
  void set_packet_handler(packet_handler fn RELOCO_LIFETIME_CAPTURE_BY_THIS) const noexcept {
    (void)handler_.replace(std::move(fn));
  }

private:
  static hw::net_mac_address resolve_mac(hw::net_device_ref dev, const netstack_config &cfg) noexcept {
    bool zero = true;
    for (auto b : cfg.mac)
      zero = zero && b == 0;
    if (!zero)
      return cfg.mac;
    if (auto m = dev.mac_address())
      return *m;
    return {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}; // locally administered
  }

  // The sockets' hooks: transmit as IPv4, and report our address.
  [[nodiscard]] reloco::local_task<void> send_ip(std::uint8_t protocol, net::ipv4_address dst,
                                                 reloco::span<const std::uint8_t> payload) const noexcept override {
    auto sent = co_await ip_.send(protocol, dst, payload);
    co_await std::move(sent);
  }
  [[nodiscard]] net::ipv4_address local_address() const noexcept override { return ip_.address(); }

  void count(std::uint32_t netstack_stats::*counter) const noexcept {
    netstack_stats s = stats_.get();
    ++(s.*counter);
    stats_.set(s);
  }

  // DHCP takes the packet first; the client is lent for the call only.
  [[nodiscard]] bool dhcp_handles(const net::ipv4_packet &pkt) const noexcept {
    if (!cfg_.dhcp)
      return false;
    auto dhcp = dhcp_.borrow_mut();
    return dhcp->handle(ip_, pkt, now_ms(io()));
  }

  // The handler is lent for the call (Rust: `RefCell<Box<dyn FnMut>>`); false if there is none.
  [[nodiscard]] bool handled(const net::ipv4_packet &pkt) const noexcept {
    auto handler = handler_.borrow_mut();
    if (!*handler)
      return false;
    (*handler)(pkt);
    return true;
  }

  static reloco::local_task<void> rx_loop(const netstack &n) noexcept {
    reloco::array<std::uint8_t, Mtu> buf{}; // in the task's frame: what the packets view
    for (;;) {
      auto pkt = co_await n.ip_.receive(buf.as_span());
      if (!pkt) {
        n.count(&netstack_stats::rx_errors);
        (void)co_await n.pause(n.cfg_.error_backoff_ms);
        continue;
      }
      if (n.dhcp_handles(*pkt) || n.deliver_udp(*pkt) || n.deliver_tcp(*pkt) || n.handled(*pkt))
        n.count(&netstack_stats::rx_handled); // DHCP, a socket or the handler took it
      else
        n.count(&netstack_stats::rx_dropped);
      co_await reloco::io::schedule(n.io()); // let other tasks run between datagrams
    }
  }

  static reloco::local_task<void> timer_loop(const netstack &n) noexcept {
    for (;;) {
      n.sync_ppp();
      if (const hw::net_device_ref dev = n.ip_.device(); dev.serviced()) {
        dev.configure_ipv4(n.ip_.config()); // an Ethernet layer answers ARP for the address in use
        (void)co_await dev.service();
      }
      if (n.cfg_.dhcp) {
        net::dhcp_datagram datagram{};
        const auto due = [&n, &datagram]() noexcept {
          auto dhcp = n.dhcp_.borrow_mut(); // lent for the build only, not across the send
          return net::dhcp_due_datagram(n.ip_, *dhcp, now_ms(n.io()), datagram);
        }();
        if (due && *due != 0) {
          auto sent = co_await n.ip_.send(net::ip_proto_udp, net::ipv4_address{255, 255, 255, 255},
                                          reloco::span<const std::uint8_t>(datagram.as_span()).first(*due));
          if (!sent)
            n.count(&netstack_stats::tx_errors);
        } else if (!due) {
          n.count(&netstack_stats::tx_errors);
        }
      }
      (void)co_await n.pause(n.cfg_.tick_ms);
    }
  }

  // A PPP link's negotiated address (and gateway) is applied while it is up, and cleared when it drops.
  void sync_ppp() const noexcept {
    const hw::net_device_ref dev = ip_.device();
    const auto link = dev.ppp_link();
    if (!link)
      return;
    if (link->ip_up()) {
      const auto want = link->ipv4();
      if (!ip_.configured() || ip_.config().address != want.address)
        ip_.configure(want);
      ppp_applied_.set(true);
    } else if (ppp_applied_.get()) {
      ip_.configure(net::ipv4_config{});
      ppp_applied_.set(false);
    }
  }

  reloco::local_task<void> pause(std::uint32_t ms) const noexcept {
    auto r = co_await reloco::io::sleep_for(io(), reloco::duration::from_millis(ms));
    co_await std::move(r);
  }

  netstack_config cfg_;
  net::ipv4_node<Mtu> ip_;
  reloco::ref_cell<net::dhcp_client> dhcp_;
  reloco::cell<netstack_stats> stats_{};
  reloco::ref_cell<packet_handler> handler_{};
  reloco::cell<bool> ppp_applied_{false};
  // Last: destroyed first, so the tasks end (and the poller stops) before the state they use goes.
  reactor::poller poller_{};
  task_handle<> rx_;
  task_handle<> tick_;
  task_handle<> tcp_;
};

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
