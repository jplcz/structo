// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file hub.hpp
 * @brief `structo::usb::usb_hub`: a USB hub, and the devices on its ports. C++20 only.
 *
 * `bootldr::usb_stack` does all of this by itself; use the class directly without that stack.
 *
 * @code
 * structo::usb::usb_hub hub{hub_dev};           // enumerated by `host`, device class 9
 * co_await co_await hub.start(host);
 * for (;;) {
 *   for (unsigned p = 0; p < hub.port_count(); ++p) {
 *     auto st = co_await hub.port_status(p);
 *     if (st && st->changed && st->connected)
 *       co_await co_await hub.enumerate(host, p, dev[p]);
 *   }
 *   (void)co_await hub.wait_change();
 * }
 * @endcode
 *
 * Which devices work behind which hub is up to the controller driver: xHCI all, EHCI all, OHCI all, DWC2 not a
 * full/low-speed device behind a high-speed hub.
 */

#include "usb_host.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/coroutine.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::usb {

/** @brief Hub class requests and features (USB 2.0 chapter 11, USB 3.x chapter 10). */
namespace hub {
inline constexpr std::uint8_t descriptor = 0x29;
inline constexpr std::uint8_t descriptor_super = 0x2A;
inline constexpr std::uint8_t request_set_depth = 12;
inline constexpr std::uint8_t in_hub = 0xA0;
inline constexpr std::uint8_t out_hub = 0x20;
inline constexpr std::uint8_t in_port = 0xA3;
inline constexpr std::uint8_t out_port = 0x23;

inline constexpr std::uint16_t port_reset = 4;
inline constexpr std::uint16_t port_power = 8;

inline constexpr std::uint16_t status_connection = 1u << 0;
inline constexpr std::uint16_t status_enable = 1u << 1;
inline constexpr std::uint16_t status_reset = 1u << 4;
inline constexpr std::uint16_t status_low_speed = 1u << 9;   ///< USB 2 hubs.
inline constexpr std::uint16_t status_high_speed = 1u << 10; ///< USB 2 hubs.
} // namespace hub

/**
 * @brief A configured hub. Shared like `usb_device`: every operation takes it shared. The `usb_host` that enumerated
 * the hub is lent to the operations that need it.
 */
class RELOCO_POINTER usb_hub {
public:
  /** @brief Ports above this are ignored: a route has no room for them. */
  static constexpr unsigned max_ports = 15;

  explicit usb_hub(const usb_device &dev RELOCO_LIFETIMEBOUND) noexcept : dev_(dev) {}

  /** @brief Whether the device descriptor of @p dev says it is a hub. */
  [[nodiscard]] static bool matches(const usb_device &dev) noexcept {
    return dev.descriptor().device_class == usb_class::hub;
  }

  /**
   * @brief Reads the hub's descriptor, tells the controller about the hub and powers its ports.
   * `error::not_found` if the device is no hub, `error::unsupported_operation` below `usb_route::max_depth` hubs.
   */
  [[nodiscard]] reloco::local_task<void> start(const usb_host &host) const noexcept {
    const auto itf = dev_.config().find_interface(usb_class::hub, any, any, 0);
    if (!itf)
      co_await reloco::unexpected(itf.error());
    const auto change = itf->find_endpoint(hw::usb_transfer_type::interrupt, hw::usb_direction::in);
    if (!change)
      co_await reloco::unexpected(reloco::error::not_found);
    if (dev_.route().depth() >= hw::usb_route::max_depth)
      co_await reloco::unexpected(reloco::error::unsupported_operation);

    const bool super = dev_.speed() >= hw::usb_speed::super;
    if (super) {
      const hw::usb_setup_packet depth{hub::out_hub, hub::request_set_depth,
                                       static_cast<std::uint16_t>(dev_.route().depth()), 0, 0};
      co_await co_await dev_.control(depth);
    }
    reloco::array<std::uint8_t, 16> d{}; // the fixed part of the descriptor is 7 bytes
    const std::uint8_t type = super ? hub::descriptor_super : hub::descriptor;
    const hw::usb_setup_packet get{hub::in_hub, request::get_descriptor, static_cast<std::uint16_t>(type << 8), 0,
                                   static_cast<std::uint16_t>(d.size())};
    const std::size_t n = co_await co_await dev_.control(get, d.as_span());
    if (n < 7 || d[1] != type || d[2] == 0)
      co_await reloco::unexpected(reloco::error::invalid_argument);
    const unsigned ports = d[2] < max_ports ? d[2] : max_ports;

    // Protocol 2: the hub has a transaction translator per port, in an alternate setting of its own.
    bool multi_tt = false;
    if (dev_.speed() == hw::usb_speed::high && dev_.descriptor().device_protocol == 2)
      if (const auto multi = dev_.config().find_interface(usb_class::hub, any, 2)) {
        const auto selected = co_await dev_.set_interface(*multi);
        multi_tt = selected.has_value();
      }

    hw::usb_hub_info info;
    info.ports = static_cast<std::uint8_t>(ports);
    info.think_time = static_cast<std::uint8_t>((d[3] >> 5) & 3);
    info.multi_tt = multi_tt;
    if (const auto told = dev_.controller().configure_hub(dev_.control_pipe(), info); !told)
      co_await reloco::unexpected(told.error());

    for (unsigned p = 0; p < ports; ++p)
      co_await co_await port_feature(request::set_feature, p, hub::port_power);
    (void)co_await host.delay(d[5] * 2u);
    change_.set(dev_.pipe_for(*change));
    multi_tt_.set(multi_tt);
    ports_.set(ports);
  }

  /** @brief The number of ports; 0 before `start()`. */
  [[nodiscard]] unsigned port_count() const noexcept { return ports_.get(); }

  /** @brief Reads a port (0-based) and acknowledges its changes, as `usb_host_controller_ref::port_status` does. */
  [[nodiscard]] reloco::local_task<hw::usb_port_status> port_status(unsigned port) const noexcept {
    const std::uint32_t v = co_await co_await read_port(port);
    const auto status = static_cast<std::uint16_t>(v), change = static_cast<std::uint16_t>(v >> 16);
    // Change bit n is cleared by feature 16 + n, except for the ones USB 3 added.
    constexpr reloco::array<std::uint8_t, 8> feature{16, 17, 18, 19, 20, 29, 25, 26};
    for (std::size_t i = 0; i < feature.size(); ++i)
      if ((change & (1u << i)) != 0)
        co_await co_await port_feature(request::clear_feature, port, feature[i]);
    hw::usb_port_status s;
    s.connected = (status & hub::status_connection) != 0;
    s.enabled = (status & hub::status_enable) != 0;
    // A port that a fault disabled must be reset again, like one with a new device.
    s.changed = (change & 1) != 0 || ((change & 2) != 0 && !s.enabled);
    s.speed = speed_of(status);
    co_return s;
  }

  /**
   * @brief Resets a port; done once the device on it is enabled and answers to address 0. `error::not_found` if there
   * is none, `error::timed_out` if the hub does not finish.
   */
  [[nodiscard]] reloco::local_task<void> reset_port(const usb_host &host, unsigned port) const noexcept {
    // The device loses its address: whatever the controller kept for it is stale.
    dev_.controller().forget_device(child_route(port, hw::usb_speed::high));
    co_await co_await port_feature(request::set_feature, port, hub::port_reset);
    std::uint32_t v = 0;
    bool done = false;
    for (unsigned i = 0; i < 50 && !done; ++i) {
      (void)co_await host.delay(10);
      v = co_await co_await read_port(port);
      if ((v & hub::status_connection) == 0)
        co_await reloco::unexpected(reloco::error::not_found);
      done = (v & hub::status_reset) == 0 && (v & hub::status_enable) != 0;
    }
    if (!done)
      co_await reloco::unexpected(reloco::error::timed_out);
    (void)co_await host.delay(10); // The device's recovery time.
    (void)co_await port_feature(request::clear_feature, port, 20);
  }

  /** @brief `usb_host::enumerate` for a device on this hub: resets the port, assigns an address, configures it. */
  [[nodiscard]] reloco::local_task<void> enumerate(const usb_host &host, unsigned port,
                                                   const usb_device &child) const noexcept {
    co_await co_await reset_port(host, port);
    const std::uint32_t v = co_await co_await read_port(port);
    const hw::usb_speed speed = speed_of(static_cast<std::uint16_t>(v));
    co_await co_await host.configure(child_route(port, speed), speed, child);
  }

  /** @brief Waits until something changes and returns which ports (bit 0 for port 0). Read those with `port_status`. */
  [[nodiscard]] reloco::local_task<std::uint32_t> wait_change() const noexcept {
    if (ports_.get() == 0)
      co_return reloco::unexpected(reloco::error::not_initialized);
    const hw::usb_pipe pipe = change_.get();
    reloco::array<std::uint8_t, 64> map{};
    const std::size_t size = pipe.max_packet < map.size() ? pipe.max_packet : map.size();
    const hw::usb_completion c = co_await dev_.controller().in(pipe, map.as_span().first(size));
    if (c.status == hw::usb_status::stall)
      (void)co_await dev_.clear_halt(pipe);
    if (const auto r = c.to_result(); !r)
      co_return reloco::unexpected(r.error());
    // Bit 0 is the hub itself: its power and over-current state, which concern nobody here.
    co_return (map[0] | (std::uint32_t{map[1]} << 8)) >> 1;
  }

  /** @brief The route of a device of @p speed on @p port. */
  [[nodiscard]] hw::usb_route child_route(unsigned port, hw::usb_speed speed) const noexcept {
    hw::usb_route r = dev_.route();
    r.path |= (port + 1) << (4 * r.depth());
    if (dev_.speed() == hw::usb_speed::high && speed < hw::usb_speed::high) {
      r.tt_address = dev_.address();
      r.tt_port = static_cast<std::uint8_t>(port + 1);
      r.tt_multi = multi_tt_.get();
    }
    return r;
  }

private:
  [[nodiscard]] hw::usb_speed speed_of(std::uint16_t status) const noexcept {
    if (dev_.speed() >= hw::usb_speed::super)
      return hw::usb_speed::super;
    if ((status & hub::status_low_speed) != 0)
      return hw::usb_speed::low;
    return (status & hub::status_high_speed) != 0 ? hw::usb_speed::high : hw::usb_speed::full;
  }

  /** The port's status, and its changes in the high half. */
  [[nodiscard]] reloco::local_task<std::uint32_t> read_port(unsigned port) const noexcept {
    reloco::array<std::uint8_t, 4> b{};
    const hw::usb_setup_packet s{hub::in_port, request::get_status, 0, static_cast<std::uint16_t>(port + 1), 4};
    const std::size_t n = co_await co_await dev_.control(s, b.as_span());
    if (n < 4)
      co_return reloco::unexpected(reloco::error::invalid_argument);
    co_return b[0] | (std::uint32_t{b[1]} << 8) | (std::uint32_t{b[2]} << 16) | (std::uint32_t{b[3]} << 24);
  }

  [[nodiscard]] reloco::local_task<void> port_feature(std::uint8_t request, unsigned port,
                                                      std::uint16_t feature) const noexcept {
    const hw::usb_setup_packet s{hub::out_port, request, feature, static_cast<std::uint16_t>(port + 1), 0};
    co_await co_await dev_.control(s);
  }

  const usb_device &dev_;
  reloco::cell<unsigned> ports_{0};
  reloco::cell<bool> multi_tt_{false};
  reloco::cell<hw::usb_pipe> change_{};
};

} // namespace structo::usb

#endif // RELOCO_HAS_COROUTINES
