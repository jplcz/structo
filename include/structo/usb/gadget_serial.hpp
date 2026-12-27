// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gadget_serial.hpp
 * @brief `structo::usb::usb_serial_function`: the board as a USB serial port (CDC-ACM: `/dev/ttyACM0`, a COM port),
 * for a `usb_gadget`. Its port is a `hw::uart_ref` backend, so consoles, log sinks and shells work on it. C++20 only.
 *
 * @code
 * structo::usb::usb_serial_function<1024, 4096> serial; // room for received and for outgoing bytes (powers of two)
 * (void)gadget.add(serial);
 * // tasks on the reactor: gadget.run(), serial.run_rx(), serial.run_tx()
 * structo::usb::usb_serial_port port(serial);
 * structo::hw::uart_ref uart(port);
 * @endcode
 *
 * Bytes written while no program has the port open on the host are kept until one does, or refused with `try_again`
 * once the ring is full; `connected()` tells. The baud rate is whatever the host says and changes nothing.
 */

#include "../hw/uart_ref.hpp"
#include "cdc_acm.hpp"
#include "gadget.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/cell.hpp>

#include <atomic>

namespace structo::usb {

template <std::size_t RxCap = 1024, std::size_t TxCap = 1024> class usb_serial_function {
  static_assert(RxCap >= 512, "RxCap must hold a high-speed packet");

public:
  usb_serial_function() noexcept = default;
  usb_serial_function(const usb_serial_function &) = delete;
  usb_serial_function &operator=(const usb_serial_function &) = delete;

  /** @brief Whether a program on the host has the port open (DTR). */
  [[nodiscard]] bool connected() const noexcept { return (lines_.load(std::memory_order_acquire) & 1) != 0; }
  /** @brief The settings the host chose. */
  [[nodiscard]] hw::uart_config line() const noexcept { return line_.get(); }

  /** @brief Moves received bytes into the ring, and `run_tx` moves written ones to the host: tasks that run until
   * `stop()`, through every disconnection. */
  [[nodiscard]] reloco::local_task<void> run_rx() const noexcept {
    auto buf = co_await rx_buf_.try_borrow_mut(); // one pump at a time
    while (!stopped_.load(std::memory_order_acquire)) {
      if (!rx_up_.get() || rx_.free() < packet) {
        co_await rx_kick_.wait();
        continue;
      }
      const hw::usb_device_controller_ref c = ctrl_.get();
      const hw::usb_completion r = co_await c.out(out_.get(), buf->as_span().first(out_.get().max_packet));
      if (r.ok())
        rx_.push(reloco::span<const std::uint8_t>(buf->as_span().first(r.actual)));
      else
        rx_up_.set(false); // until the host configures the device again
    }
  }
  [[nodiscard]] reloco::local_task<void> run_tx() const noexcept {
    auto buf = co_await tx_buf_.try_borrow_mut();
    bool whole = false; // the last packet was a full one: the host waits for more
    while (!stopped_.load(std::memory_order_acquire)) {
      const std::size_t n = tx_up_.get() && connected() ? tx_.pop(buf->as_span().first(in_.get().max_packet)) : 0;
      if (n == 0 && !(whole && tx_up_.get() && connected())) {
        whole = false;
        co_await tx_kick_.wait();
        continue;
      }
      const hw::usb_device_controller_ref c = ctrl_.get();
      const hw::usb_completion r = co_await c.in(in_.get(), reloco::span<const std::uint8_t>(buf->as_span().first(n)));
      whole = r.ok() && n == in_.get().max_packet;
      if (!r.ok())
        tx_up_.set(false);
    }
  }
  /** @brief Ends both tasks. Stop the gadget first: that ends the transfer they may be waiting for. */
  void stop() const noexcept {
    stopped_.store(true, std::memory_order_release);
    rx_kick_.notify();
    tx_kick_.notify();
  }

  // ---- a function of a usb_gadget ----

  reloco::result<void> describe(descriptor_writer &w) const noexcept {
    w.association(2, usb_class::cdc, cdc::subclass_acm, 1);
    const std::uint8_t comm = w.interface(usb_class::cdc, cdc::subclass_acm, 1);
    const auto data = static_cast<std::uint8_t>(comm + 1);
    // Header (CDC 1.10), no call management, line coding and serial state, the union of the two interfaces.
    const reloco::array<std::uint8_t, 19> functional{5, 0x24, 0, 0x10, 0x01, 5,    0x24, 1,    0,   data,
                                                     4, 0x24, 2, 0x02, 5,    0x24, 6,    comm, data};
    w.raw(functional.as_span());
    w.interrupt(hw::usb_direction::in, 16, 32);
    w.interface(usb_class::cdc_data, 0, 0);
    w.bulk(hw::usb_direction::in);
    w.bulk(hw::usb_direction::out);
    return w.status();
  }
  void enable(const hw::usb_device_controller_ref &c RELOCO_LIFETIME_CAPTURE_BY_THIS,
              const function_pipes &pipes) const noexcept {
    ctrl_.set(c);
    in_.set(pipes[1]);
    out_.set(pipes[2]);
    rx_up_.set(true);
    tx_up_.set(true);
    rx_kick_.notify();
    tx_kick_.notify();
  }
  void disable() const noexcept {
    rx_up_.set(false);
    tx_up_.set(false);
    lines_.store(0, std::memory_order_release);
  }
  reloco::result<std::size_t> control(const hw::usb_setup_packet &s, reloco::span<std::uint8_t> data) const noexcept {
    switch (s.request) {
    case cdc::req_set_line_coding: {
      if (s.device_to_host() || data.size() != 7)
        return reloco::unexpected(reloco::error::invalid_argument);
      hw::uart_config c = line_.get();
      c.baud_rate = std::uint32_t{data[0]} | (std::uint32_t{data[1]} << 8) | (std::uint32_t{data[2]} << 16) |
                    (std::uint32_t{data[3]} << 24);
      if (data[4] <= 2)
        c.stop_bits = static_cast<decltype(c.stop_bits)>(data[4]);
      if (data[5] <= 4)
        c.parity = static_cast<decltype(c.parity)>(data[5]);
      if (data[6] >= 5 && data[6] <= 8)
        c.data_bits = static_cast<decltype(c.data_bits)>(data[6]);
      line_.set(c);
      return std::size_t{0};
    }
    case cdc::req_get_line_coding: {
      if (!s.device_to_host() || data.size() < 7)
        return reloco::unexpected(reloco::error::invalid_argument);
      const auto b = cdc_acm<>::encode_line_coding(line_.get());
      for (std::size_t i = 0; i < b.size(); ++i)
        data[i] = b[i];
      return b.size();
    }
    case cdc::req_set_control_line_state:
      lines_.store(static_cast<std::uint8_t>(s.value & 3), std::memory_order_release);
      tx_kick_.notify();
      return std::size_t{0};
    default:
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
  }

  // ---- the board's side: one writer and one reader ----

  [[nodiscard]] bool tx_ready() const noexcept { return tx_.free() > 0; }
  [[nodiscard]] bool rx_ready() const noexcept { return !rx_.empty(); }
  reloco::result<void> put(std::uint8_t b) const noexcept {
    if (!tx_.push(b))
      return reloco::unexpected(reloco::error::try_again);
    tx_kick_.notify();
    return {};
  }
  reloco::result<std::uint8_t> get() const noexcept {
    std::uint8_t b = 0;
    if (!rx_.pop(b))
      return reloco::unexpected(reloco::error::try_again);
    if (rx_.free() == packet) // the pump waits for this much
      rx_kick_.notify();
    return b;
  }

private:
  static constexpr std::size_t packet = 512;

  reloco::cell<hw::usb_device_controller_ref> ctrl_{};
  reloco::cell<hw::usb_pipe> in_{};
  reloco::cell<hw::usb_pipe> out_{};
  reloco::cell<hw::uart_config> line_{};
  reloco::cell<bool> rx_up_{false};
  reloco::cell<bool> tx_up_{false};
  mutable std::atomic<std::uint8_t> lines_{0};
  mutable std::atomic<bool> stopped_{false};
  byte_ring<RxCap> rx_;
  byte_ring<TxCap> tx_;
  event rx_kick_;
  event tx_kick_;
  reloco::ref_cell<reloco::array<std::uint8_t, packet>> rx_buf_{};
  reloco::ref_cell<reloco::array<std::uint8_t, packet>> tx_buf_{};
};

/** @brief The board's side of a `usb_serial_function`: the `hw::uart_ref` backend. */
template <typename Function> class RELOCO_POINTER usb_serial_port {
public:
  explicit usb_serial_port(const Function &f RELOCO_LIFETIMEBOUND) noexcept : function_(f) {}
  [[nodiscard]] const Function &function() const noexcept RELOCO_LIFETIMEBOUND { return function_; }

private:
  const Function &function_;
};

} // namespace structo::usb

namespace structo::hw {

template <typename Function> struct uart_traits<usb::usb_serial_port<Function>> {
  using port = usb::usb_serial_port<Function>;
  static reloco::result<void> configure(port &, const uart_config &) noexcept { return {}; } // the host decides
  static reloco::result<bool> tx_ready(port &p) noexcept { return p.function().tx_ready(); }
  static reloco::result<bool> rx_ready(port &p) noexcept { return p.function().rx_ready(); }
  static reloco::result<void> try_put_byte(port &p, std::uint8_t b) noexcept { return p.function().put(b); }
  static reloco::result<std::uint8_t> try_get_byte(port &p) noexcept { return p.function().get(); }
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
