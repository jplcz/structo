// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file cdc_acm.hpp
 * @brief USB CDC-ACM (virtual serial port) host driver exposed as a `hw::uart_ref` backend. C++20 only.
 *
 * `cdc_acm` buffers bytes in two lock-free rings, so the port's non-blocking `try_put_byte` /
 * `try_get_byte` work while two long-running coroutines (the RX and TX pumps) move data over the bulk endpoints.
 *
 * Once attached, `split()` lends the device out as three handles (as embassy's `CdcAcmClass::split()`): the RX
 * pump, the TX pump and the port (the UART side). Each reaches only its own side of the rings, so the pump tasks
 * and the code using the port run side by side without sharing a `&mut`.
 *
 * @code
 * structo::usb::cdc_acm<256, 256> serial;       // 256-byte RX and TX rings (powers of two)
 * co_await serial.attach(dev);                  // dev: a configured usb_device exposing a CDC-ACM function
 * auto parts = serial.split();
 * auto rx = parts.rx.run();                     // pump tasks: spawn them on your reactor (reloco::io::spawn);
 * auto tx = parts.tx.run();                     // they finish after detach()
 * structo::hw::uart_ref uart{parts.port};       // use as any UART (console, logger sink ...)
 * (void)uart.configure({.baud_rate = 9600});    // sent to the device as SET_LINE_CODING
 * uart.write_string("hello\r\n");               // queued, sent by the TX pump
 * @endcode
 */

#include "../hw/uart_ref.hpp"
#include "event.hpp"
#include "usb_host.hpp"

#include <reloco/optional_ref.hpp>
#include <reloco/value_ptr.hpp>

#if RELOCO_HAS_COROUTINES

namespace structo::usb {

namespace cdc {
inline constexpr std::uint8_t subclass_acm = 0x02;
inline constexpr std::uint8_t subclass_ecm = 0x06;
inline constexpr std::uint8_t req_set_line_coding = 0x20;
inline constexpr std::uint8_t req_get_line_coding = 0x21;
inline constexpr std::uint8_t req_set_control_line_state = 0x22;
inline constexpr std::uint8_t req_set_ethernet_packet_filter = 0x43;
} // namespace cdc

template <std::size_t RxCap, std::size_t TxCap> class cdc_acm_rx_pump;
template <std::size_t RxCap, std::size_t TxCap> class cdc_acm_tx_pump;
template <std::size_t RxCap, std::size_t TxCap> class cdc_acm_port;

/** @brief The three handles `cdc_acm::split()` lends the device out as. */
template <std::size_t RxCap, std::size_t TxCap> struct cdc_acm_parts {
  cdc_acm_rx_pump<RxCap, TxCap> rx;
  cdc_acm_tx_pump<RxCap, TxCap> tx;
  cdc_acm_port<RxCap, TxCap> port;
};

template <std::size_t RxCap = 256, std::size_t TxCap = 256> class RELOCO_POINTER cdc_acm {
public:
  static constexpr std::size_t max_packet_limit = 512;

  /** @brief Finds the comm + data interfaces, asserts DTR/RTS and sends the current line coding. */
  [[nodiscard]] reloco::local_task<void> attach(const usb_device &dev RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    config_view cfg = dev.config();
    auto comm = cfg.find_interface(usb_class::cdc, cdc::subclass_acm);
    if (!comm)
      co_await reloco::unexpected(comm.error());
    const auto data = cfg.find_interface(usb_class::cdc_data);
    if (!data)
      co_await reloco::unexpected(data.error());
    const auto in = data->find_endpoint(hw::usb_transfer_type::bulk, hw::usb_direction::in);
    const auto out = data->find_endpoint(hw::usb_transfer_type::bulk, hw::usb_direction::out);
    if (!in || !out)
      co_await reloco::unexpected(reloco::error::not_found);
    if (in->max_packet == 0 || in->max_packet > max_packet_limit || out->max_packet == 0 ||
        out->max_packet > max_packet_limit)
      co_await reloco::unexpected(reloco::error::invalid_argument);

    dev_ = dev;
    in_ = dev.pipe_for(*in);
    out_ = dev.pipe_for(*out);

    hw::usb_setup_packet s{request_type::class_out_interface, cdc::req_set_control_line_state, 0x0003, comm->number, 0};
    auto r = co_await dev.control(s);
    if (!r)
      co_await reloco::unexpected(r.error());
    comm_if_ = comm->number;
    attached_.store(true, std::memory_order_release);
    line_dirty_.store(true, std::memory_order_release);
    tx_kick_.notify();
  }

  [[nodiscard]] bool attached() const noexcept { return attached_.load(std::memory_order_acquire); }

  /** @brief Lends the device out as the RX pump, the TX pump and the port; it stays borrowed while they live. */
  [[nodiscard]] cdc_acm_parts<RxCap, TxCap> split() & noexcept RELOCO_LIFETIMEBOUND;

  /** @brief Marks the device gone and lets the pumps finish (also `port.detach()` once split). */
  void detach() noexcept {
    attached_.store(false, std::memory_order_release);
    tx_kick_.notify();
    rx_space_.notify();
  }

  /** @brief CDC PSTN line coding: dwDTERate, bCharFormat, bParityType, bDataBits. */
  [[nodiscard]] static reloco::array<std::uint8_t, 7> encode_line_coding(const hw::uart_config &c) noexcept {
    return {static_cast<std::uint8_t>(c.baud_rate),       static_cast<std::uint8_t>(c.baud_rate >> 8),
            static_cast<std::uint8_t>(c.baud_rate >> 16), static_cast<std::uint8_t>(c.baud_rate >> 24),
            static_cast<std::uint8_t>(c.stop_bits),       static_cast<std::uint8_t>(c.parity),
            static_cast<std::uint8_t>(c.data_bits)};
  }

private:
  friend class cdc_acm_rx_pump<RxCap, TxCap>;
  friend class cdc_acm_tx_pump<RxCap, TxCap>;
  friend class cdc_acm_port<RxCap, TxCap>;

  // Receive pump: bulk IN -> RX ring. Reads only when the ring can take a whole packet.
  [[nodiscard]] reloco::local_task<void> run_rx() noexcept {
    while (attached()) {
      if (rx_.free() < in_.max_packet) {
        co_await rx_space_.wait();
        continue;
      }
      hw::usb_completion c = co_await dev_->controller().in(in_, rx_buf_.as_span().subspan(0, in_.max_packet));
      if (c.ok()) {
        rx_.push(reloco::span<const std::uint8_t>(rx_buf_.as_span().subspan(0, c.actual)));
      } else if (c.status == hw::usb_status::stall) {
        auto r = co_await dev_->clear_halt(in_);
        if (!r)
          break;
      } else if (c.status != hw::usb_status::timeout) {
        break;
      }
    }
    detach();
  }

  // Transmit pump: line-coding updates and TX ring -> bulk OUT.
  [[nodiscard]] reloco::local_task<void> run_tx() noexcept {
    while (attached()) {
      if (line_dirty_.exchange(false, std::memory_order_acq_rel)) {
        reloco::array<std::uint8_t, 7> lc = encode_line_coding(line_);
        hw::usb_setup_packet s{request_type::class_out_interface, cdc::req_set_line_coding, 0, comm_if_, 7};
        hw::usb_completion c = co_await dev_->controller().control(dev_->control_pipe(), s,
                                                                   reloco::span<std::uint8_t>(lc.data(), lc.size()));
        if (c.status == hw::usb_status::disconnected || c.status == hw::usb_status::cancelled)
          break;
        continue;
      }
      const std::size_t n = tx_.pop(tx_buf_.as_span().subspan(0, out_.max_packet));
      if (n == 0) {
        co_await tx_kick_.wait();
        continue;
      }
      hw::usb_completion c =
          co_await dev_->controller().out(out_, reloco::span<const std::uint8_t>(tx_buf_.as_span().subspan(0, n)));
      if (c.status == hw::usb_status::stall) {
        auto r = co_await dev_->clear_halt(out_);
        if (!r)
          break;
      } else if (!c.ok() && c.status != hw::usb_status::timeout) {
        break;
      }
    }
    detach();
  }

  // The port's side (non-blocking).

  reloco::result<void> configure(const hw::uart_config &cfg) noexcept {
    line_ = cfg;
    line_dirty_.store(true, std::memory_order_release);
    tx_kick_.notify();
    return {};
  }
  [[nodiscard]] bool tx_ready() const noexcept { return tx_.free() > 0; }
  [[nodiscard]] bool rx_ready() const noexcept { return !rx_.empty(); }
  reloco::result<void> put(std::uint8_t b) noexcept {
    if (!attached() || !tx_.push(b))
      return reloco::unexpected(reloco::error::try_again);
    tx_kick_.notify();
    return {};
  }
  reloco::result<std::uint8_t> get() noexcept {
    std::uint8_t b = 0;
    if (!rx_.pop(b))
      return reloco::unexpected(reloco::error::try_again);
    rx_space_.notify();
    return b;
  }

  reloco::optional<const usb_device &> dev_; // set by attach(): the device the pumps talk to
  hw::usb_pipe in_{};
  hw::usb_pipe out_{};
  std::uint8_t comm_if_ = 0;
  hw::uart_config line_{};
  std::atomic<bool> attached_{false};
  std::atomic<bool> line_dirty_{false};
  byte_ring<RxCap> rx_;
  byte_ring<TxCap> tx_;
  event tx_kick_;
  event rx_space_;
  reloco::array<std::uint8_t, max_packet_limit> rx_buf_{};
  reloco::array<std::uint8_t, max_packet_limit> tx_buf_{};
};

/** @brief The RX pump of a split `cdc_acm`: `run()` moves bulk IN packets into the RX ring. */
template <std::size_t RxCap, std::size_t TxCap> class RELOCO_POINTER cdc_acm_rx_pump {
public:
  /** @brief The pump task; it borrows the device and ends after `detach()` or a fatal transfer error. */
  RELOCO_CORO_WRAPPER [[nodiscard]] reloco::local_task<void> run() const noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed, which outlives this handle; the RX pump alone fills the RX "
                  "ring and uses the IN pipe and its buffer") {
      return acm_->run_rx();
    }
  }

private:
  friend class cdc_acm<RxCap, TxCap>;
  explicit cdc_acm_rx_pump(cdc_acm<RxCap, TxCap> &acm RELOCO_LIFETIMEBOUND) noexcept : acm_(&acm) {}
  reloco::value_ptr<cdc_acm<RxCap, TxCap>> acm_;
};

/** @brief The TX pump of a split `cdc_acm`: `run()` sends line-coding updates and the TX ring over bulk OUT. */
template <std::size_t RxCap, std::size_t TxCap> class RELOCO_POINTER cdc_acm_tx_pump {
public:
  /** @brief The pump task; it borrows the device and ends after `detach()` or a fatal transfer error. */
  RELOCO_CORO_WRAPPER [[nodiscard]] reloco::local_task<void> run() const noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed, which outlives this handle; the TX pump alone drains the TX "
                  "ring and uses the OUT pipe and its buffer; it reads the line coding only after the port published "
                  "it (line_dirty_, acquire)") {
      return acm_->run_tx();
    }
  }

private:
  friend class cdc_acm<RxCap, TxCap>;
  explicit cdc_acm_tx_pump(cdc_acm<RxCap, TxCap> &acm RELOCO_LIFETIMEBOUND) noexcept : acm_(&acm) {}
  reloco::value_ptr<cdc_acm<RxCap, TxCap>> acm_;
};

/** @brief The port of a split `cdc_acm`: the UART side (a `hw::uart_ref` backend). */
template <std::size_t RxCap, std::size_t TxCap> class RELOCO_POINTER cdc_acm_port {
public:
  [[nodiscard]] bool attached() const noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed, which outlives this handle; attached_ is atomic") {
      return acm_->attached();
    }
  }
  /** @brief Marks the device gone and lets the pumps finish. */
  void detach() noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed, which outlives this handle; detach stores an atomic and "
                  "wakes the pumps") {
      acm_->detach();
    }
  }
  reloco::result<void> configure(const hw::uart_config &cfg) noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed; the port alone writes the line coding, published to the TX "
                  "pump through line_dirty_ (release)") {
      return acm_->configure(cfg);
    }
  }
  [[nodiscard]] bool tx_ready() const noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed; reads the TX ring's fill level") { return acm_->tx_ready(); }
  }
  [[nodiscard]] bool rx_ready() const noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed; reads the RX ring's fill level") { return acm_->rx_ready(); }
  }
  reloco::result<void> put(std::uint8_t b) noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed; the port alone fills the TX ring") { return acm_->put(b); }
  }
  reloco::result<std::uint8_t> get() noexcept {
    RELOCO_UNSAFE("acm_ is the device split() borrowed; the port alone drains the RX ring") { return acm_->get(); }
  }

private:
  friend class cdc_acm<RxCap, TxCap>;
  explicit cdc_acm_port(cdc_acm<RxCap, TxCap> &acm RELOCO_LIFETIMEBOUND) noexcept : acm_(&acm) {}
  reloco::value_ptr<cdc_acm<RxCap, TxCap>> acm_;
};

template <std::size_t RxCap, std::size_t TxCap> cdc_acm_parts<RxCap, TxCap> cdc_acm<RxCap, TxCap>::split() & noexcept {
  return {cdc_acm_rx_pump<RxCap, TxCap>(*this), cdc_acm_tx_pump<RxCap, TxCap>(*this),
          cdc_acm_port<RxCap, TxCap>(*this)};
}

} // namespace structo::usb

namespace structo::hw {

template <std::size_t RxCap, std::size_t TxCap> struct uart_traits<usb::cdc_acm_port<RxCap, TxCap>> {
  using port = usb::cdc_acm_port<RxCap, TxCap>;
  static reloco::result<void> configure(port &p, const uart_config &c) noexcept { return p.configure(c); }
  static reloco::result<bool> tx_ready(port &p) noexcept { return p.tx_ready(); }
  static reloco::result<bool> rx_ready(port &p) noexcept { return p.rx_ready(); }
  static reloco::result<void> try_put_byte(port &p, std::uint8_t b) noexcept { return p.put(b); }
  static reloco::result<std::uint8_t> try_get_byte(port &p) noexcept { return p.get(); }
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
