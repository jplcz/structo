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
 * to `set_packet_handler()` or is counted as dropped. No TCP yet.
 *
 * Tasks (frames come from `reloco::default_allocator()`):
 * - *rx*: loops on `ipv4_node::receive()`, feeds DHCP, passes the rest to the
 *   packet handler (or drops it). Receive errors back off for
 *   `error_backoff_ms` so a faulty link cannot starve other tasks.
 * - *timer*: every `tick_ms` lets the DHCP client retransmit/renew.
 *
 * The device itself still has to be polled: `poll_with()` polls a
 * `polled_net_device` every round of the reactor (an IRQ driven device needs none).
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
 * net.poll_with(pnd);                    // call pnd.poll() every round of the reactor
 * net.start();                           // spawn the rx and timer tasks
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
#include "udp_socket.hpp"
#include <reloco/lifetime.hpp>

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
};

/** @brief Counters kept by `netstack`. */
struct netstack_stats {
  std::uint32_t rx_dropped = 0; ///< Datagrams nobody handled.
  std::uint32_t rx_handled = 0; ///< Datagrams consumed by DHCP or the packet handler.
  std::uint32_t rx_errors = 0;  ///< Failed receives.
  std::uint32_t tx_errors = 0;  ///< Failed DHCP transmissions.
};

template <std::size_t Mtu = 1006> class RELOCO_POINTER netstack : public udp_demux {
public:
  /** @brief Handler for IPv4 datagrams the stack does not process itself; the packet is valid only during the call. */
  using packet_fn = void (*)(void *ctx, const net::ipv4_packet &pkt) noexcept;

  /** @param alloc Heap of the sockets' queues and send buffers. */
  netstack(const reactor &r RELOCO_LIFETIMEBOUND, hw::net_device_ref dev RELOCO_LIFETIMEBOUND,
           const netstack_config &cfg = {},
           reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND = reloco::default_allocator()) noexcept
      : udp_demux(r, alloc, this, &send_udp, &local_address), cfg_(cfg), ip_(dev, cfg.static_ip),
        dhcp_(resolve_mac(dev, cfg), cfg.xid_seed), rx_(r), tick_(r) {}
  netstack(const netstack &) = delete;
  netstack &operator=(const netstack &) = delete;
  ~netstack() = default; // the task handles, declared last, end the tasks first

  /** @brief Calls `pnd.poll()` every round of the reactor, until the netstack is destroyed. */
  template <typename Backend>
  [[nodiscard]] reloco::result<void>
  poll_with(hw::polled_net_device<Backend> &pnd RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    poller_.on_poll([&pnd]() noexcept { pnd.poll(); });
    poller_.start(io());
    return {};
  }

  /** @brief Spawns the rx and timer tasks. `error::invalid_state` if already started. */
  [[nodiscard]] reloco::result<void> start() noexcept {
    if (rx_.running() || tick_.running())
      return reloco::unexpected(reloco::error::invalid_state);
    if (auto rx = rx_.spawn(rx_loop(*this)); !rx)
      return reloco::unexpected(rx.error());
    if (auto tick = tick_.spawn(timer_loop(*this)); !tick) {
      rx_.abort_now();
      return reloco::unexpected(tick.error());
    }
    return {};
  }

  /** @brief Ends both tasks at once (also done by the destructor). Not from inside them. */
  void stop() noexcept {
    rx_.abort_now();
    tick_.abort_now();
  }

  /**
   * @brief Takes the address (and gateway) from a PPP link: each timer tick the negotiated IPv4
   * configuration is applied while `link.ip_up()`, and cleared when the link drops. The link must
   * outlive the netstack (usually `ppp_device::link()`).
   */
  void use_ppp(net::ppp_link &link RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept { ppp_ = &link; }

  /**
   * @brief Runs over an Ethernet layer: each timer tick the current IPv4 configuration (static or DHCP) is
   * pushed into `eth` when it changed, and its ARP service (replies, announcements, retries, parked datagram)
   * is run. `eth` must be the device the netstack was constructed with (`net_device_ref{eth}`) and outlive it.
   */
  template <std::size_t EMtu, std::size_t Slots>
  void use_ethernet(hw::ethernet_device<EMtu, Slots> &eth RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    eth_ = &eth;
    eth_sync_ = [](void *e, const net::ipv4_config &c) noexcept {
      auto &d = *static_cast<hw::ethernet_device<EMtu, Slots> *>(e);
      const auto &cur = d.config();
      if (cur.address != c.address || cur.netmask != c.netmask || cur.gateway != c.gateway)
        d.configure(c);
    };
    eth_service_ = &service_ethernet<EMtu, Slots>;
  }

  [[nodiscard]] bool running() const noexcept { return rx_.running() && tick_.running(); }
  /** @brief True once the node has an address (static or leased). */
  [[nodiscard]] bool ready() const noexcept { return ip_.configured(); }
  [[nodiscard]] const net::ipv4_config &config() const & noexcept RELOCO_LIFETIMEBOUND { return ip_.config(); }

  [[nodiscard]] const net::ipv4_config &config() const && = delete;
  [[nodiscard]] const netstack_stats &stats() const & noexcept RELOCO_LIFETIMEBOUND { return stats_; }

  [[nodiscard]] const netstack_stats &stats() const && = delete;
  [[nodiscard]] net::dhcp_state dhcp_state() const noexcept { return dhcp_.state(); }
  /** @brief The IPv4 endpoint, for future protocol layers. */
  [[nodiscard]] net::ipv4_node<Mtu> &ip() & noexcept RELOCO_LIFETIMEBOUND { return ip_; }

  /** @brief Receives every datagram that is not DHCP, ICMP echo or UDP for a bound `udp_socket` (`nullptr` = drop
   * them). */
  void set_packet_handler(packet_fn fn, void *ctx RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    handler_ = fn;
    handler_ctx_ = ctx;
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

  // udp_demux hooks: transmit a UDP datagram as IPv4, and report our address.
  static reloco::local_task<void> send_udp(void *self, net::ipv4_address dst,
                                           reloco::span<const std::uint8_t> udp) noexcept {
    auto sent = co_await static_cast<netstack *>(self)->ip_.send(net::ip_proto_udp, dst, udp);
    co_await std::move(sent);
  }
  static net::ipv4_address local_address(void *self) noexcept { return static_cast<netstack *>(self)->ip_.address(); }

  static reloco::local_task<void> rx_loop(netstack &n) noexcept {
    for (;;) {
      auto pkt = co_await n.ip_.receive();
      if (!pkt) {
        ++n.stats_.rx_errors;
        (void)co_await n.pause(n.cfg_.error_backoff_ms);
        continue;
      }
      if (n.cfg_.dhcp && n.dhcp_.handle(n.ip_, *pkt, now_ms(n.io()))) {
        ++n.stats_.rx_handled;
      } else if (n.deliver_udp(*pkt)) {
        ++n.stats_.rx_handled; // queued on a bound udp_socket
      } else if (n.handler_ != nullptr) {
        ++n.stats_.rx_handled;
        n.handler_(n.handler_ctx_, *pkt);
      } else {
        ++n.stats_.rx_dropped;
      }
      co_await reloco::io::schedule(n.io()); // let other tasks run between datagrams
    }
  }

  static reloco::local_task<void> timer_loop(netstack &n) noexcept {
    for (;;) {
      n.sync_ppp();
      if (n.eth_ != nullptr) {
        n.eth_sync_(n.eth_, n.ip_.config());
        (void)co_await n.eth_service_(n.eth_);
      }
      if (n.cfg_.dhcp) {
        auto sent = co_await net::dhcp_send_due(n.ip_, n.dhcp_, now_ms(n.io()));
        if (!sent)
          ++n.stats_.tx_errors;
      }
      (void)co_await n.pause(n.cfg_.tick_ms);
    }
  }

  void sync_ppp() noexcept {
    if (ppp_ == nullptr)
      return;
    if (ppp_->ip_up()) {
      const auto want = ppp_->ipv4();
      if (!ip_.configured() || ip_.config().address != want.address)
        ip_.configure(want);
      ppp_applied_ = true;
    } else if (ppp_applied_) {
      ip_.configure(net::ipv4_config{});
      ppp_applied_ = false;
    }
  }

  reloco::local_task<void> pause(std::uint32_t ms) noexcept {
    auto r = co_await reloco::io::sleep_for(io(), reloco::duration::from_millis(ms));
    co_await std::move(r);
  }

  netstack_config cfg_;
  net::ipv4_node<Mtu> ip_;
  net::dhcp_client dhcp_;
  netstack_stats stats_{};
  packet_fn handler_ = nullptr;
  void *handler_ctx_ = nullptr;
  net::ppp_link *ppp_ = nullptr;
  void *eth_ = nullptr;
  void (*eth_sync_)(void *, const net::ipv4_config &) noexcept = nullptr;
  template <std::size_t EMtu, std::size_t Slots>
  RELOCO_CORO_WRAPPER static reloco::local_task<void> service_ethernet(void *e RELOCO_LIFETIMEBOUND) noexcept {
    return static_cast<hw::ethernet_device<EMtu, Slots> *>(e)->service();
  }

  reloco::local_task<void> (*eth_service_)(void *) noexcept = nullptr;
  bool ppp_applied_ = false;
  // Last: destroyed first, so the tasks end (and the poller stops) before the state they use goes.
  reactor::poller poller_{};
  task_handle<> rx_;
  task_handle<> tick_;
};

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
