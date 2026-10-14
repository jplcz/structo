// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file pl011.hpp
 * @brief `structo::sim::pl011`: a behavioural model of the Arm PrimeCell PL011 UART on top of the simulator
 * framework. It implements the register map of `structo::arch::arm::pl011_regs`, so `structo::arch::arm::pl011_uart`
 * (and any other PL011 driver, e.g. Linux's amba-pl011 or a BSD `uart(4)` front end) runs unchanged against it.
 * See docs/sim_uart.md for the full rule set.
 *
 * The model is a *device*: software sees the registers; the host side (your pseudo-driver glue, a test, a
 * terminal bridge) feeds received bytes with `rx_push()` and collects transmitted bytes through a function-pointer
 * sink. Time is not modelled implicitly: transmission is instantaneous by default, or controlled by
 * `set_tx_instant(false)` + `tx_drain()`; the receive-timeout interrupt is raised by the host calling `rx_idle()`.
 *
 * @code
 * structo::sim::pl011 uart;                                   // 24 MHz UARTCLK, 16-deep FIFOs
 * structo::sim::bus<4, 2> bus;
 * (void)bus.try_map(0x0900'0000, uart.registers("uart0"));    // QEMU virt's UART0 address
 *
 * // sink: called with every byte the guest transmits. ctx: whatever is passed to set_tx_sink().
 * static void to_console(void *ctx, std::uint8_t byte) noexcept { static_cast<console *>(ctx)->put(byte); }
 * uart.set_tx_sink(&to_console, &my_console);
 *
 * // UARTINTR: level interrupt line toward your interrupt-controller model (see irq.hpp).
 * uart.irq().connect(&gic_set_spi_level, &gic);
 *
 * // Host side: bytes typed on the console reach the guest's RX FIFO (false = dropped: UART disabled or FIFO full).
 * bool taken = uart.rx_push('x');
 * @endcode
 */

#include "../../arch/arm/uart_pl011.hpp"
#include "../device.hpp"
#include "../irq.hpp"
#include "../reg_bank.hpp"
#include "../sim_types.hpp"

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Called with every byte the model transmits (not called in loopback mode). */
using uart_tx_fn = void (*)(void *ctx, std::uint8_t byte) noexcept;

/** @brief Model parameters. */
struct RELOCO_COPYABLE pl011_config {
  std::uint32_t uartclk_hz = 24'000'000; ///< Input clock, used only by `pl011::baud_rate()`.
};

/** @brief Line format decoded from `UARTLCR_H`. */
struct RELOCO_COPYABLE uart_frame {
  unsigned data_bits = 5;
  bool parity = false;
  bool even_parity = false;
  bool two_stop_bits = false;
  bool fifo_enabled = false;
};

namespace detail {

namespace pl = structo::arch::arm::pl011_regs;

inline constexpr std::size_t pl011_idx_dr = 0;
inline constexpr std::size_t pl011_idx_rsr = 1;
inline constexpr std::size_t pl011_idx_fr = 2;
inline constexpr std::size_t pl011_idx_ilpr = 3;
inline constexpr std::size_t pl011_idx_ibrd = 4;
inline constexpr std::size_t pl011_idx_fbrd = 5;
inline constexpr std::size_t pl011_idx_lcr_h = 6;
inline constexpr std::size_t pl011_idx_cr = 7;
inline constexpr std::size_t pl011_idx_ifls = 8;
inline constexpr std::size_t pl011_idx_imsc = 9;
inline constexpr std::size_t pl011_idx_ris = 10;
inline constexpr std::size_t pl011_idx_mis = 11;
inline constexpr std::size_t pl011_idx_icr = 12;
inline constexpr std::size_t pl011_idx_dmacr = 13;
inline constexpr std::size_t pl011_idx_id = 14; // PeriphID0..3, PCellID0..3
inline constexpr std::size_t pl011_reg_count = pl011_idx_id + 8;

inline constexpr std::size_t pl011_fifo_depth = 16;

[[nodiscard]] constexpr reloco::array<reg_def, pl011_reg_count> make_pl011_defs(reg_read_fn rd,
                                                                                 reg_write_fn wr) noexcept {
  reloco::array<reg_def, pl011_reg_count> d{};
  constexpr std::uint32_t all = 0xffff'ffffu;
  d[pl011_idx_dr] = reg_def{pl::dr, 0, 0, 0, 0, 0, rd, wr};
  d[pl011_idx_rsr] = reg_def{pl::rsr_ecr, 0, 0, 0, 0, 0, rd, wr};
  d[pl011_idx_fr] = reg_def{pl::fr, 0, all, 0, 0, 0, rd, nullptr};
  d[pl011_idx_ilpr] = reg_def{pl::ilpr, 0, ~0xffu, 0, 0, 0, nullptr, nullptr};
  d[pl011_idx_ibrd] = reg_def{pl::ibrd, 0, ~0xffffu, 0, 0, 0, nullptr, nullptr};
  d[pl011_idx_fbrd] = reg_def{pl::fbrd, 0, ~0x3fu, 0, 0, 0, nullptr, nullptr};
  d[pl011_idx_lcr_h] = reg_def{pl::lcr_h, 0, ~0xffu, 0, 0, 0, nullptr, wr};
  d[pl011_idx_cr] = reg_def{pl::cr, 0x0300, ~0xff87u, 0, 0, 0, nullptr, wr};
  d[pl011_idx_ifls] = reg_def{pl::ifls, 0x12, ~0x3fu, 0, 0, 0, nullptr, wr};
  d[pl011_idx_imsc] = reg_def{pl::imsc, 0, ~pl::int_all, 0, 0, 0, nullptr, wr};
  d[pl011_idx_ris] = reg_def{pl::ris, 0, all, 0, 0, 0, rd, nullptr};
  d[pl011_idx_mis] = reg_def{pl::mis, 0, all, 0, 0, 0, rd, nullptr};
  d[pl011_idx_icr] = reg_def{pl::icr, 0, 0, 0, 0, 0, nullptr, wr};
  d[pl011_idx_dmacr] = reg_def{pl::dmacr, 0, ~0x7u, 0, 0, 0, nullptr, nullptr};
  // PeriphID0..3 (part 0x011, rev 1) then the standard PrimeCell PCellID0..3.
  const reloco::array<std::uint32_t, 8> ids{{0x11, 0x10, 0x14, 0x00, 0x0d, 0xf0, 0x05, 0xb1}};
  for (std::size_t k = 0; k < 8; ++k)
    d[pl011_idx_id + k] = reg_def{static_cast<std::uint32_t>(pl::periph_id0 + 4 * k), ids[k], all, 0, 0, 0, nullptr, nullptr};
  return d;
}

} // namespace detail

/** @brief PL011 model. Owns its register bank, FIFOs and interrupt line: neither copyable nor movable. */
class RELOCO_OWNER pl011 {
public:
  explicit pl011(pl011_config cfg = {}) noexcept
      : cfg_(cfg), defs_(detail::make_pl011_defs(&hook_read, &hook_write)), bank_(defs_) {
    bank_.set_context(this);
    bank_.set_reset_hook(&hook_reset);
    bank_.reset();
  }
  pl011(const pl011 &) = delete;
  pl011 &operator=(const pl011 &) = delete;
  pl011(pl011 &&) = delete;
  pl011 &operator=(pl011 &&) = delete;

  /** @brief The register page as a mappable device of @p window_size bytes. */
  [[nodiscard]] device registers(const char *RELOCO_STATIC_STR name = "pl011",
                                 std::uint64_t window_size = 0x1000) & noexcept RELOCO_LIFETIMEBOUND {
    return device(&reg_ops, this, window_size, name);
  }

  /** @brief `UARTINTR`: high while any enabled (masked-in) interrupt source is pending. */
  [[nodiscard]] irq_out &irq() & noexcept RELOCO_LIFETIMEBOUND { return irq_; }
  [[nodiscard]] irq_out &irq() && = delete;

  /** @brief Installs the transmit sink (`nullptr` discards transmitted bytes). */
  void set_tx_sink(uart_tx_fn fn, void *ctx) noexcept {
    tx_fn_ = fn;
    tx_ctx_ = ctx;
  }

  /** @brief `true` (default): a byte written to `UARTDR` is transmitted at once while the UART and TX are
   * enabled. `false`: it waits in the TX FIFO until `tx_drain()`, which lets tests observe FIFO fullness and the
   * level-triggered TX interrupt. */
  void set_tx_instant(bool instant) noexcept { tx_instant_ = instant; }

  /** @brief Back to power-on state (registers, FIFOs, interrupts); modem inputs are kept. */
  void reset() noexcept { bank_.reset(); }

  // ---- Host side: receive ----

  /** @brief Delivers one received byte. Returns `false` if it was dropped: UART or RX disabled, or the FIFO was
   * full (which also sets the overrun error and `OERIS`). @p errors is a mask of `pl011_regs::dr_fe/dr_pe/dr_be`. */
  bool rx_push(std::uint8_t byte, std::uint32_t errors = 0) noexcept {
    return receive(byte, errors & (detail::pl::dr_fe | detail::pl::dr_pe | detail::pl::dr_be));
  }

  /** @brief Delivers @p text byte by byte; returns how many were accepted (stops at the first drop). */
  std::size_t rx_push(reloco::string_view text) noexcept {
    std::size_t n = 0;
    for (const char c : text) {
      if (!rx_push(static_cast<std::uint8_t>(static_cast<unsigned char>(c))))
        break;
      ++n;
    }
    return n;
  }

  /** @brief Signals that the line has been idle for 32 bit periods: raises the receive-timeout interrupt if the
   * RX FIFO is non-empty. It clears on `UARTICR`, on new data, or when the FIFO is drained. */
  void rx_idle() noexcept {
    if (rx_count_ != 0) {
      sticky_ |= detail::pl::int_rt;
      update_irq();
    }
  }

  /** @brief Sets the modem status inputs (`UARTFR` CTS/DSR/DCD/RI bits, 1 = asserted as the register shows them)
   * and latches the matching modem interrupt on every change. */
  void set_modem_inputs(std::uint32_t fr_bits) noexcept {
    namespace pl = detail::pl;
    const std::uint32_t mask = pl::fr_cts | pl::fr_dsr | pl::fr_dcd | pl::fr_ri;
    const std::uint32_t changed = (modem_ ^ fr_bits) & mask;
    modem_ = fr_bits & mask;
    if ((changed & pl::fr_cts) != 0)
      sticky_ |= pl::int_cts;
    if ((changed & pl::fr_dsr) != 0)
      sticky_ |= pl::int_dsr;
    if ((changed & pl::fr_dcd) != 0)
      sticky_ |= pl::int_dcd;
    if ((changed & pl::fr_ri) != 0)
      sticky_ |= pl::int_ri;
    update_irq();
  }

  // ---- Host side: transmit ----

  /** @brief Number of bytes waiting in the TX FIFO. */
  [[nodiscard]] std::size_t tx_pending() const noexcept { return tx_count_; }

  /** @brief Transmits up to @p max waiting bytes (needs UART and TX enabled); returns how many were sent. */
  std::size_t tx_drain(std::size_t max = detail::pl011_fifo_depth) noexcept {
    std::size_t n = 0;
    while (tx_count_ != 0 && n < max && tx_enabled()) {
      const std::uint8_t b = tx_[tx_head_];
      tx_head_ = (tx_head_ + 1) % detail::pl011_fifo_depth;
      --tx_count_;
      transmit(b);
      ++n;
    }
    refresh_levels();
    return n;
  }

  /** @brief Total bytes ever transmitted (including loopback). */
  [[nodiscard]] std::uint64_t tx_total() const noexcept { return tx_total_; }

  // ---- Observers ----

  /** @brief Bytes waiting in the RX FIFO. */
  [[nodiscard]] std::size_t rx_pending() const noexcept { return rx_count_; }

  /** @brief Baud rate from `UARTIBRD`/`UARTFBRD` and the configured clock; 0 while `UARTIBRD` is 0. */
  [[nodiscard]] std::uint32_t baud_rate() const noexcept {
    const std::uint64_t ibrd = bank_.value(detail::pl011_idx_ibrd);
    const std::uint64_t fbrd = bank_.value(detail::pl011_idx_fbrd) & 0x3fu;
    const std::uint64_t div = ibrd * 64 + fbrd;
    if (ibrd == 0)
      return 0;
    return static_cast<std::uint32_t>(((std::uint64_t{cfg_.uartclk_hz} * 4) / div) & 0xffff'ffffu);
  }

  /** @brief Line format from `UARTLCR_H`. */
  [[nodiscard]] uart_frame frame() const noexcept {
    const std::uint32_t l = bank_.value(detail::pl011_idx_lcr_h);
    uart_frame f;
    f.data_bits = 5 + ((l >> 5) & 3u);
    f.parity = (l & 2u) != 0;
    f.even_parity = (l & 4u) != 0;
    f.two_stop_bits = (l & 8u) != 0;
    f.fifo_enabled = (l & detail::pl::lcr_h_fen) != 0;
    return f;
  }

  /** @brief The register bank (hardware side: bypasses masks and hooks), for tests and tooling. */
  [[nodiscard]] reg_bank<detail::pl011_reg_count> &bank() & noexcept RELOCO_LIFETIMEBOUND { return bank_; }
  [[nodiscard]] reg_bank<detail::pl011_reg_count> &bank() && = delete;

private:
  // NOLINTBEGIN(reloco-no-raw-pointer): raw function-pointer hooks and contexts are the framework's ABI
  [[nodiscard]] std::uint32_t cr() const noexcept { return bank_.value(detail::pl011_idx_cr); }
  [[nodiscard]] bool fifo_on() const noexcept {
    return (bank_.value(detail::pl011_idx_lcr_h) & detail::pl::lcr_h_fen) != 0;
  }
  [[nodiscard]] std::size_t depth() const noexcept { return fifo_on() ? detail::pl011_fifo_depth : 1; }
  [[nodiscard]] bool uart_on() const noexcept { return (cr() & detail::pl::cr_uarten) != 0; }
  [[nodiscard]] bool tx_enabled() const noexcept { return uart_on() && (cr() & detail::pl::cr_txe) != 0; }
  [[nodiscard]] bool rx_enabled() const noexcept { return uart_on() && (cr() & detail::pl::cr_rxe) != 0; }

  /** FIFO trigger level selected by 3 `UARTIFLS` bits: 1/8, 1/4, 1/2, 3/4, 7/8 of 16 (reserved values = 1/2). */
  [[nodiscard]] static std::size_t trigger(std::uint32_t sel) noexcept {
    switch (sel & 7u) {
    case 0:
      return 2;
    case 1:
      return 4;
    case 3:
      return 12;
    case 4:
      return 14;
    default:
      return 8;
    }
  }

  /** Latches/clears the RX and TX FIFO-level interrupts on condition edges (see docs/sim_uart.md). */
  void refresh_levels() noexcept {
    namespace pl = detail::pl;
    const std::uint32_t ifls = bank_.value(detail::pl011_idx_ifls);
    const std::size_t rx_trig = fifo_on() ? trigger(ifls >> 3) : 1;
    const std::size_t tx_trig = fifo_on() ? trigger(ifls) : 0;
    const bool rx_cond = rx_count_ != 0 && rx_count_ >= rx_trig;
    const bool tx_cond = tx_count_ <= tx_trig;
    if (rx_cond && !rx_cond_)
      sticky_ |= pl::int_rx;
    if (!rx_cond)
      sticky_ &= ~pl::int_rx;
    if (tx_cond && !tx_cond_)
      sticky_ |= pl::int_tx;
    if (!tx_cond)
      sticky_ &= ~pl::int_tx;
    if (rx_count_ == 0)
      sticky_ &= ~pl::int_rt;
    rx_cond_ = rx_cond;
    tx_cond_ = tx_cond;
    update_irq();
  }

  void update_irq() noexcept {
    irq_.set((sticky_ & bank_.value(detail::pl011_idx_imsc) & detail::pl::int_all) != 0);
  }

  bool receive(std::uint8_t byte, std::uint32_t errors) noexcept {
    namespace pl = detail::pl;
    if (!rx_enabled())
      return false;
    if (rx_count_ >= depth()) {
      rsr_ |= pl::dr_oe >> 8;
      sticky_ |= pl::int_oe;
      update_irq();
      return false;
    }
    rx_[(rx_head_ + rx_count_) % detail::pl011_fifo_depth] = static_cast<std::uint16_t>((byte | errors) & 0xffffu);
    ++rx_count_;
    if ((errors & pl::dr_fe) != 0)
      sticky_ |= pl::int_fe;
    if ((errors & pl::dr_pe) != 0)
      sticky_ |= pl::int_pe;
    if ((errors & pl::dr_be) != 0)
      sticky_ |= pl::int_be;
    sticky_ &= ~pl::int_rt; // fresh data restarts the idle period
    refresh_levels();
    return true;
  }

  void transmit(std::uint8_t byte) noexcept {
    ++tx_total_;
    if ((cr() & detail::pl::cr_lbe) != 0)
      (void)receive(byte, 0);
    else if (tx_fn_ != nullptr)
      tx_fn_(tx_ctx_, byte);
  }

  void tx_push(std::uint8_t byte) noexcept {
    if (tx_count_ >= depth())
      return; // the register write is lost, as the TRM says for a full FIFO
    tx_[(tx_head_ + tx_count_) % detail::pl011_fifo_depth] = byte;
    ++tx_count_;
    if (tx_instant_)
      (void)tx_drain(detail::pl011_fifo_depth);
    else
      refresh_levels();
  }

  [[nodiscard]] std::uint32_t read_dr() noexcept {
    if (rx_count_ == 0)
      return 0;
    const std::uint32_t v = rx_[rx_head_];
    rx_head_ = (rx_head_ + 1) % detail::pl011_fifo_depth;
    --rx_count_;
    rsr_ |= (v >> 8) & 0xfu;
    refresh_levels();
    return v;
  }

  [[nodiscard]] std::uint32_t flags() const noexcept {
    namespace pl = detail::pl;
    std::uint32_t fr = modem_;
    if (tx_count_ != 0)
      fr |= pl::fr_busy;
    if (rx_count_ == 0)
      fr |= pl::fr_rxfe;
    if (rx_count_ >= depth())
      fr |= pl::fr_rxff;
    if (tx_count_ == 0)
      fr |= pl::fr_txfe;
    if (tx_count_ >= depth())
      fr |= pl::fr_txff;
    return fr;
  }

  static std::uint32_t hook_read(void *ctx, std::size_t index, std::uint32_t value) noexcept {
    auto &s = *static_cast<pl011 *>(ctx);
    switch (index) {
    case detail::pl011_idx_dr:
      return s.read_dr();
    case detail::pl011_idx_rsr:
      return s.rsr_;
    case detail::pl011_idx_fr:
      return s.flags();
    case detail::pl011_idx_ris:
      return s.sticky_ & detail::pl::int_all;
    case detail::pl011_idx_mis:
      return s.sticky_ & s.bank_.value(detail::pl011_idx_imsc) & detail::pl::int_all;
    default:
      return value;
    }
  }

  static std::uint32_t hook_write(void *ctx, std::size_t index, std::uint32_t /*old_value*/, std::uint32_t new_value,
                                  std::uint32_t raw) noexcept {
    auto &s = *static_cast<pl011 *>(ctx);
    switch (index) {
    case detail::pl011_idx_dr:
      s.tx_push(static_cast<std::uint8_t>(raw & 0xffu));
      return 0;
    case detail::pl011_idx_rsr: // any write to UARTECR clears the error flags
      s.rsr_ = 0;
      return 0;
    case detail::pl011_idx_icr:
      s.sticky_ &= ~(raw & detail::pl::int_all);
      s.update_irq();
      return 0;
    case detail::pl011_idx_imsc:
      s.bank_.set_value(index, new_value);
      s.update_irq();
      return new_value;
    case detail::pl011_idx_cr:
    case detail::pl011_idx_lcr_h:
    case detail::pl011_idx_ifls:
      s.bank_.set_value(index, new_value);
      if (s.tx_instant_)
        (void)s.tx_drain(detail::pl011_fifo_depth); // enabling TX releases bytes held in the FIFO
      s.refresh_levels();
      return new_value;
    default:
      return new_value;
    }
  }

  static void hook_reset(void *ctx) noexcept {
    auto &s = *static_cast<pl011 *>(ctx);
    s.rx_head_ = s.rx_count_ = s.tx_head_ = s.tx_count_ = 0;
    s.rsr_ = 0;
    s.sticky_ = 0;
    s.rx_cond_ = false;
    s.tx_cond_ = false;
    s.refresh_levels(); // empty TX FIFO: TXRIS is set after reset, as on hardware
  }

  static bus_status reg_access(void *ctx, std::uint64_t offset, txn *t) noexcept {
    return static_cast<pl011 *>(ctx)->bank_.access(offset, t);
  }
  static void reg_reset(void *ctx) noexcept { static_cast<pl011 *>(ctx)->reset(); }
  static constexpr device_ops reg_ops{&reg_access, &reg_reset};

  uart_tx_fn tx_fn_ = nullptr;
  void *tx_ctx_ = nullptr;
  // NOLINTEND(reloco-no-raw-pointer)

  pl011_config cfg_;
  reloco::array<reg_def, detail::pl011_reg_count> defs_;
  reg_bank<detail::pl011_reg_count> bank_;
  irq_out irq_;
  reloco::array<std::uint16_t, detail::pl011_fifo_depth> rx_{};
  reloco::array<std::uint8_t, detail::pl011_fifo_depth> tx_{};
  std::size_t rx_head_ = 0;
  std::size_t rx_count_ = 0;
  std::size_t tx_head_ = 0;
  std::size_t tx_count_ = 0;
  std::uint32_t rsr_ = 0;
  std::uint32_t sticky_ = 0;
  std::uint32_t modem_ = 0;
  std::uint64_t tx_total_ = 0;
  bool rx_cond_ = false;
  bool tx_cond_ = false;
  bool tx_instant_ = true;
};

} // namespace structo::sim
