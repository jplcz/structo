// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file dwc2_udc.hpp
 * @brief `structo::hw::dwc2_udc<Env>`: device mode of the Synopsys DesignWare USB 2.0 OTG core (DWC2), as in many
 * microcontrollers and boards (STM32, Raspberry Pi, Rockchip). C++20 only (empty otherwise).
 *
 * @code
 * structo::hw::dwc2_udc<my_usb_env> udc(env);              // the same Env as for dwc2_hcd: see usb_hcd_env.hpp
 * structo::hw::usb_device_controller_ref ref(udc);
 * structo::usb::usb_gadget gadget(ref, identity, buffer);  // connects, and serves the host
 * // from the controller's interrupt handler, or often from a loop:
 * udc.irq();
 * @endcode
 *
 * Needs a core with Internal DMA and a transmit FIFO per endpoint (all but the oldest). Control, bulk and interrupt
 * endpoints; data goes through a buffer per open endpoint, below 4 GiB. The board switches the PHY's clock and power
 * on, and tells the core that VBUS is there where its pins do not (`GOTGCTL` overrides on STM32).
 */

#include "dwc2_regs.hpp"
#include "usb_device_controller_ref.hpp"
#include "usb_hcd_env.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/optional.hpp>

namespace structo::hw {

/** @brief Board configuration of the core in device mode. */
struct dwc2_device_config {
  dwc2_phy phy = dwc2_phy::utmi_8bit;
  bool full_speed_only = false; ///< Never high speed, even if the PHY can. Implied by `fs_serial`.
  std::uint8_t ahb_burst = 0;   ///< GAHBCFG.HBstLen (0 single, 1 INCR, 3 INCR4, 5 INCR8, 7 INCR16).
  // FIFO sizes in 32-bit words; all must fit the core's memory. An endpoint's packet must fit its FIFO: 128 words for
  // high-speed bulk, 16 for full speed, and twice that is faster.
  std::uint16_t rx_fifo_words = 280;
  std::uint16_t ep0_tx_fifo_words = 32;
  reloco::array<std::uint16_t, 8> tx_fifo_words{256, 256, 32, 0, 0, 0, 0, 0}; ///< Of IN endpoints 1, 2, ...
  std::uint16_t buffer_bytes = 4096; ///< Per endpoint; rounded to whole packets. Longer transfers go in pieces.
};

/** @brief DWC2 device controller driver over `Env`, with up to @p Endpoints endpoints per direction besides 0. */
template <typename Env, std::size_t Endpoints = 4> class RELOCO_POINTER dwc2_udc {
  static_assert(is_usb_hcd_env_v<Env>, "Env does not satisfy the USB controller environment contract");
  static_assert(Endpoints >= 1 && Endpoints <= 8, "1 to 8 endpoints per direction");

public:
  explicit dwc2_udc(const Env &env RELOCO_LIFETIMEBOUND, const dwc2_device_config &cfg = {}) noexcept
      : env_(env), regs_(env), cfg_(cfg) {}
  dwc2_udc(const dwc2_udc &) = delete;
  dwc2_udc &operator=(const dwc2_udc &) = delete;
  ~dwc2_udc() { disconnect(); }

  [[nodiscard]] usb_device_limits limits() const noexcept {
    usb_device_limits l;
    l.max_speed = full_speed_only() ? usb_speed::full : usb_speed::high;
    const std::uint32_t dirs = regs_.rd(dwc2::reg_ghwcfg1); // two bits per endpoint: 0 both, 1 IN, 2 OUT
    const std::uint32_t in = (regs_.rd(dwc2::reg_ghwcfg4) >> dwc2::hw4_numineps_shift) & 0xFu;
    const std::uint32_t all = (regs_.rd(dwc2::reg_ghwcfg2) >> dwc2::hw2_numdeveps_shift) & 0xFu;
    for (std::size_t n = 1; n <= Endpoints && n <= in && n <= all; ++n) {
      if (((dirs >> (2 * n)) & 3u) == 2 || cfg_.tx_fifo_words[n - 1] == 0)
        break;
      l.in_endpoints = static_cast<std::uint8_t>(n);
    }
    for (std::size_t n = 1; n <= Endpoints && n <= all; ++n) {
      if (((dirs >> (2 * n)) & 3u) == 1)
        break;
      l.out_endpoints = static_cast<std::uint8_t>(n);
    }
    return l;
  }

  /** @brief Resets the core into device mode and pulls the line up. Errors: `unsupported_operation` (not a DWC2 core,
   * or one without the needed options), `invalid_argument` (FIFO sizes), `allocation_failed`, `timed_out`. */
  [[nodiscard]] reloco::result<void> connect(const usb_device_handlers &h RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    if (handlers_)
      return reloco::unexpected(reloco::error::invalid_state);
    if (auto r = regs_.identify(); !r)
      return r;
    if ((regs_.rd(dwc2::reg_ghwcfg4) & dwc2::hw4_dedicated_fifos) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    const std::uint32_t depth = regs_.rd(dwc2::reg_ghwcfg3) >> dwc2::hw3_dfifo_depth_shift;
    std::uint32_t total = std::uint32_t{cfg_.rx_fifo_words} + cfg_.ep0_tx_fifo_words;
    for (const std::uint16_t w : cfg_.tx_fifo_words)
      total += w;
    if (cfg_.rx_fifo_words < 16 || cfg_.ep0_tx_fifo_words < 16 || total > depth || cfg_.ahb_burst > 0xFu)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (!eps_[0].bounce.allocate(env_, ep0_out_bytes, 64) || !eps_[1].bounce.allocate(env_, ep0_packet, 64) ||
        !below_4g(0) || !below_4g(1)) {
      eps_[0].bounce.reset();
      eps_[1].bounce.reset();
      return reloco::unexpected(reloco::error::allocation_failed);
    }

    regs_.select_phy(cfg_.phy);
    if (auto r = regs_.reset(); !r)
      return r;
    regs_.wr(dwc2::reg_gusbcfg, regs_.rd(dwc2::reg_gusbcfg) | dwc2::usb_force_device | usb_timeout_max);
    bool device = false;
    for (unsigned i = 0; i < mode_spin_limit && !device; ++i)
      device = (regs_.rd(dwc2::reg_gintsts) & dwc2::int_curmod_host) == 0;
    if (!device)
      return reloco::unexpected(reloco::error::timed_out);
    regs_.wr(dwc2::reg_pcgcctl, 0); // clocks on
    regs_.wr(dwc2::reg_dctl, regs_.rd(dwc2::reg_dctl) | dwc2::dctl_disconnect);
    regs_.wr(dwc2::reg_dcfg, dwc2::dcfg_nz_status_out | (cfg_.phy == dwc2_phy::fs_serial ? dwc2::dcfg_speed_full_serial
                                                         : cfg_.full_speed_only          ? dwc2::dcfg_speed_full
                                                                                         : 0u));

    std::uint32_t at = cfg_.rx_fifo_words;
    regs_.wr(dwc2::reg_grxfsiz, at);
    regs_.wr(dwc2::reg_gnptxfsiz, (std::uint32_t{cfg_.ep0_tx_fifo_words} << 16) | at);
    at += cfg_.ep0_tx_fifo_words;
    for (std::size_t i = 0; i < cfg_.tx_fifo_words.size() && cfg_.tx_fifo_words[i] != 0; ++i) {
      regs_.wr(dwc2::reg_dieptxf1 + 4 * i, (std::uint32_t{cfg_.tx_fifo_words[i]} << 16) | at);
      at += cfg_.tx_fifo_words[i];
    }
    if (!regs_.flush_fifos())
      return reloco::unexpected(reloco::error::timed_out);

    regs_.wr(dwc2::reg_daintmsk, 0);
    regs_.wr(dwc2::reg_diepmsk, dwc2::epi_complete | dwc2::epi_ahb_error);
    regs_.wr(dwc2::reg_doepmsk, dwc2::epi_complete | dwc2::epi_ahb_error | dwc2::epi_setup);
    regs_.wr(dwc2::reg_gotgint, 0xFFFF'FFFFu);
    regs_.wr(dwc2::reg_gintsts, 0xFFFF'FFFFu);
    regs_.wr(dwc2::reg_gintmsk, dwc2::int_otg | dwc2::int_suspend | dwc2::int_reset | dwc2::int_enum_done |
                                    dwc2::int_in_ep | dwc2::int_out_ep | dwc2::int_wakeup);
    regs_.wr(dwc2::reg_gahbcfg,
             (std::uint32_t{cfg_.ahb_burst} << dwc2::ahb_hbstlen_shift) | dwc2::ahb_dma_en | dwc2::ahb_glbl_intr_msk);
    handlers_ = h;
    regs_.wr(dwc2::reg_dctl, regs_.rd(dwc2::reg_dctl) & ~dwc2::dctl_disconnect);
    return {};
  }

  /** @brief Takes the pull-up away, resets the core and completes every transfer with `cancelled`. */
  void disconnect() noexcept {
    if (!handlers_)
      return;
    handlers_.reset();
    regs_.wr(dwc2::reg_gintmsk, 0);
    regs_.wr(dwc2::reg_gahbcfg, regs_.rd(dwc2::reg_gahbcfg) & ~dwc2::ahb_glbl_intr_msk);
    regs_.wr(dwc2::reg_dctl, regs_.rd(dwc2::reg_dctl) | dwc2::dctl_disconnect);
    if (regs_.reset()) // no DMA from here on
      regs_.wr(dwc2::reg_dctl, regs_.rd(dwc2::reg_dctl) | dwc2::dctl_disconnect);
    for (std::size_t i = 0; i < eps_.size(); ++i) {
      eps_[i].open = false;
      eps_[i].bounce.reset();
    }
    for (std::size_t i = 0; i < eps_.size(); ++i)
      finish(i, usb_status::cancelled);
  }

  /** @brief Interrupt handler body; may also be called periodically from a polled loop. */
  void irq() noexcept {
    if (!handlers_)
      return;
    const std::uint32_t st = regs_.rd(dwc2::reg_gintsts) & regs_.rd(dwc2::reg_gintmsk);
    regs_.wr(dwc2::reg_gintsts, st & (dwc2::int_suspend | dwc2::int_reset | dwc2::int_enum_done | dwc2::int_wakeup));
    if ((st & dwc2::int_otg) != 0) {
      const std::uint32_t otg = regs_.rd(dwc2::reg_gotgint);
      regs_.wr(dwc2::reg_gotgint, otg);
      if ((otg & dwc2::otg_session_end) != 0) {
        bus_reset();
        report(usb_bus_event::disconnect);
        return;
      }
    }
    // What was finished before a reset is finished: transfers first.
    if ((st & (dwc2::int_in_ep | dwc2::int_out_ep)) != 0 && (st & dwc2::int_reset) == 0)
      service_endpoints();
    if ((st & dwc2::int_reset) != 0)
      bus_reset();
    if ((st & dwc2::int_enum_done) != 0) {
      // 0 is high speed; 1 and 3 are full speed on either kind of PHY.
      speed_ = ((regs_.rd(dwc2::reg_dsts) >> 1) & 3u) == 0 ? usb_speed::high : usb_speed::full;
      arm_setup();
      report(usb_bus_event::reset);
    }
    if ((st & dwc2::int_suspend) != 0)
      report(usb_bus_event::suspend);
    if ((st & dwc2::int_wakeup) != 0)
      report(usb_bus_event::resume);
  }
  /** @brief Alias of `irq()` for polled setups. */
  void poll() noexcept { irq(); }

  void set_address(std::uint8_t address) noexcept { // the core waits for the status stage by itself
    regs_.wr(dwc2::reg_dcfg, (regs_.rd(dwc2::reg_dcfg) & ~dwc2::dcfg_address_mask) |
                                 (std::uint32_t{address} << dwc2::dcfg_address_shift));
  }

  [[nodiscard]] reloco::result<void> open(const usb_pipe &p) noexcept {
    if (!handlers_ || p.endpoint == 0 || p.endpoint > Endpoints || p.type == usb_transfer_type::isochronous ||
        p.max_packet == 0 || p.max_packet > 1024)
      return reloco::unexpected(reloco::error::invalid_argument);
    const std::size_t i = index_of(p);
    if (is_in(i) && p.max_packet > std::size_t{4} * cfg_.tx_fifo_words[p.endpoint - 1])
      return reloco::unexpected(reloco::error::invalid_argument);
    close(p);
    const std::size_t packets = cfg_.buffer_bytes > p.max_packet ? cfg_.buffer_bytes / p.max_packet : 1;
    // Every packet but the last of a piece must end on a word; a piece of one packet always does.
    eps_[i].capacity = (p.max_packet & 3u) == 0 ? packets * p.max_packet : p.max_packet;
    if (!eps_[i].bounce.allocate(env_, eps_[i].capacity, 64) || !below_4g(i)) {
      eps_[i].bounce.reset();
      return reloco::unexpected(reloco::error::allocation_failed);
    }
    eps_[i].max_packet = p.max_packet;
    eps_[i].open = true;
    eps_[i].halted = false;
    std::uint32_t ctl = p.max_packet | dwc2::epc_active | dwc2::epc_set_data0 | dwc2::epc_set_nak |
                        (static_cast<std::uint32_t>(p.type) << dwc2::epc_type_shift);
    if (is_in(i))
      ctl |= std::uint32_t{p.endpoint} << dwc2::epc_fifo_shift;
    regs_.wr(reg(i, dwc2::ep_int), 0xFFFF'FFFFu);
    regs_.wr(reg(i, dwc2::ep_ctl), ctl);
    regs_.wr(dwc2::reg_daintmsk, regs_.rd(dwc2::reg_daintmsk) | daint_bit(i));
    return {};
  }

  void close(const usb_pipe &p) noexcept {
    if (p.endpoint == 0 || p.endpoint > Endpoints || !eps_[index_of(p)].open)
      return;
    const std::size_t i = index_of(p);
    regs_.wr(dwc2::reg_daintmsk, regs_.rd(dwc2::reg_daintmsk) & ~daint_bit(i));
    disable(i);
    regs_.wr(reg(i, dwc2::ep_ctl), dwc2::epc_set_nak);
    eps_[i].open = false;
    eps_[i].bounce.reset();
    finish(i, usb_status::cancelled);
  }

  void set_halt(const usb_pipe &p, bool halt) noexcept {
    if (!handlers_ || p.endpoint > Endpoints)
      return;
    if (p.endpoint == 0) {
      if (halt) { // the core ends it with the next SETUP packet
        regs_.wr(reg(0, dwc2::ep_ctl), control_of(0) | dwc2::epc_stall);
        regs_.wr(reg(1, dwc2::ep_ctl), control_of(1) | dwc2::epc_stall);
      }
      return;
    }
    const std::size_t i = index_of(p);
    if (!eps_[i].open)
      return;
    if (halt) {
      eps_[i].halted = true;
      regs_.wr(reg(i, dwc2::ep_ctl), control_of(i) | dwc2::epc_stall);
      return;
    }
    regs_.wr(reg(i, dwc2::ep_ctl), (control_of(i) & ~dwc2::epc_stall) | dwc2::epc_set_data0);
    if (eps_[i].halted) {
      eps_[i].halted = false;
      if (eps_[i].reg.busy() && !eps_[i].armed)
        arm(i);
    }
  }
  [[nodiscard]] bool halted(const usb_pipe &p) const noexcept {
    return p.endpoint != 0 && p.endpoint <= Endpoints && eps_[index_of(p)].halted;
  }

  [[nodiscard]] reloco::result<void> submit(usb_transfer &t RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    const usb_pipe p = t.pipe;
    if (!handlers_ || p.endpoint > Endpoints)
      return reloco::unexpected(reloco::error::invalid_state);
    const std::size_t i = index_of(p);
    if (p.endpoint != 0 && !eps_[i].open)
      return reloco::unexpected(reloco::error::invalid_state);
    if (eps_[i].reg.busy())
      return reloco::unexpected(reloco::error::busy);
    eps_[i].reg.bind(t);
    eps_[i].done = 0;
    if (!eps_[i].halted)
      arm(i);
    return {};
  }

  void cancel(usb_transfer &t) noexcept {
    for (std::size_t i = 0; i < eps_.size(); ++i)
      if (eps_[i].reg.holds(t)) {
        disable(i);
        eps_[i].reg.clear();
      }
  }

private:
  static constexpr unsigned mode_spin_limit = 1000000; // the switch takes up to 25 ms
  static constexpr std::uint32_t usb_timeout_max = 7;  // GUSBCFG.TOutCal: the most tolerant
  static constexpr std::uint32_t ep0_packet = 64;
  static constexpr std::uint32_t setup_room = 24; // three SETUP packets, as many as may come back to back
  static constexpr std::size_t ep0_out_bytes = setup_room > ep0_packet ? setup_room : ep0_packet;

  /** Endpoint n is eps_[2n] for OUT and eps_[2n + 1] for IN. */
  struct endpoint {
    registered_transfer reg;
    usb_dma_block<Env> bounce;
    std::size_t capacity = ep0_packet; ///< The largest piece.
    std::size_t done = 0;              ///< Bytes of the transfer moved so far.
    std::size_t piece = 0;             ///< Size of the piece the core works on.
    std::uint32_t max_packet = ep0_packet;
    bool open = false;
    bool halted = false;
    bool armed = false; ///< The core works on a piece.
  };

  [[nodiscard]] static constexpr bool is_in(std::size_t i) noexcept { return (i & 1) != 0; }
  [[nodiscard]] static constexpr std::size_t index_of(const usb_pipe &p) noexcept {
    return std::size_t{2} * p.endpoint + (p.direction == usb_direction::in ? 1 : 0);
  }
  [[nodiscard]] static constexpr std::size_t reg(std::size_t i, std::size_t r) noexcept {
    return (is_in(i) ? dwc2::reg_in_base : dwc2::reg_out_base) + (i / 2) * dwc2::reg_ep_stride + r;
  }
  [[nodiscard]] static constexpr std::uint32_t daint_bit(std::size_t i) noexcept {
    return std::uint32_t{1} << (i / 2 + (is_in(i) ? 0 : 16));
  }
  [[nodiscard]] bool full_speed_only() const noexcept {
    return cfg_.full_speed_only || cfg_.phy == dwc2_phy::fs_serial;
  }
  [[nodiscard]] bool below_4g(std::size_t i) const noexcept {
    return eps_[i].bounce.phys_at(i == 0 ? ep0_out_bytes : eps_[i].capacity) <= 0x1'0000'0000ull;
  }
  /** The endpoint's control register without the bits that act when written. */
  [[nodiscard]] std::uint32_t control_of(std::size_t i) const noexcept {
    return regs_.rd(reg(i, dwc2::ep_ctl)) & ~dwc2::epc_actions;
  }
  [[nodiscard]] bool enabled(std::size_t i) const noexcept {
    return (regs_.rd(reg(i, dwc2::ep_ctl)) & dwc2::epc_enable) != 0;
  }

  void report(usb_bus_event e) noexcept {
    if (handlers_) {
      const usb_device_handlers h = *handlers_;
      h.bus(e, speed_);
    }
  }

  /** Ends the transfer of endpoint @p i, if there is one. The transfer may come back with the next. */
  void finish(std::size_t i, usb_status status) noexcept {
    eps_[i].armed = false;
    if (!eps_[i].reg.busy())
      return;
    const std::size_t done = eps_[i].done;
    eps_[i].reg.take().complete(status, done);
  }

  /** Stops the core's work on an endpoint. Endpoint 0 always listens for SETUP packets, so its OUT side only NAKs. */
  void disable(std::size_t i) noexcept {
    eps_[i].armed = false;
    if (i == 0) {
      regs_.wr(reg(0, dwc2::ep_ctl), control_of(0) | dwc2::epc_set_nak);
      return;
    }
    if (!enabled(i))
      return;
    if (is_in(i)) {
      regs_.wr(reg(i, dwc2::ep_ctl), control_of(i) | dwc2::epc_set_nak);
      (void)regs_.wait(reg(i, dwc2::ep_int), dwc2::epi_nak_effective, true);
    } else {
      regs_.wr(dwc2::reg_dctl, regs_.rd(dwc2::reg_dctl) | dwc2::dctl_set_out_nak);
      (void)regs_.wait(dwc2::reg_gintsts, dwc2::int_global_out_nak, true);
    }
    regs_.wr(reg(i, dwc2::ep_ctl), control_of(i) | dwc2::epc_disable | dwc2::epc_set_nak);
    (void)regs_.wait(reg(i, dwc2::ep_int), dwc2::epi_disabled, true);
    regs_.wr(reg(i, dwc2::ep_int), 0xFFFF'FFFFu);
    if (is_in(i))
      (void)regs_.flush_tx(static_cast<std::uint32_t>(i / 2));
    else
      regs_.wr(dwc2::reg_dctl, regs_.rd(dwc2::reg_dctl) | dwc2::dctl_clear_out_nak);
  }

  /** Starts the next piece of endpoint @p i's transfer. */
  void arm(std::size_t i) noexcept {
    eps_[i].armed = true;
    if (i == 0) {
      eps_[0].piece = ep0_packet;
      listen(dwc2::epc_clear_nak);
      return;
    }
    const std::size_t left = eps_[i].reg.transfer().buffer.size() - eps_[i].done;
    const std::size_t mps = eps_[i].max_packet;
    std::size_t n = left < eps_[i].capacity ? left : eps_[i].capacity;
    std::size_t packets = n == 0 ? 1 : (n + mps - 1) / mps;
    if (is_in(i)) {
      const usb_transfer &t = eps_[i].reg.transfer();
      eps_[i].bounce.copy_in(0, reloco::span<const std::uint8_t>(t.buffer.subspan(eps_[i].done, n)));
    } else {
      n = packets * mps; // the core receives whole packets
    }
    eps_[i].piece = n;
    regs_.barrier();
    regs_.wr(reg(i, dwc2::ep_tsiz),
             (static_cast<std::uint32_t>(packets) << dwc2::tsiz_pktcnt_shift) | static_cast<std::uint32_t>(n));
    regs_.wr(reg(i, dwc2::ep_dma), static_cast<std::uint32_t>(eps_[i].bounce.phys_at(0)));
    regs_.wr(reg(i, dwc2::ep_ctl), control_of(i) | dwc2::epc_enable | dwc2::epc_clear_nak);
  }

  /** Endpoint 0 OUT: room for SETUP packets, which always get in, and for a data packet, which does only once @p more
   * has cleared the NAK. */
  void listen(std::uint32_t more) noexcept {
    regs_.wr(reg(0, dwc2::ep_tsiz),
             (3u << dwc2::tsiz0_setup_count_shift) | (1u << dwc2::tsiz_pktcnt_shift) | ep0_packet);
    regs_.wr(reg(0, dwc2::ep_dma), static_cast<std::uint32_t>(eps_[0].bounce.phys_at(0)));
    regs_.wr(reg(0, dwc2::ep_ctl), control_of(0) | dwc2::epc_enable | more);
  }
  void arm_setup() noexcept {
    regs_.wr(dwc2::reg_daintmsk, regs_.rd(dwc2::reg_daintmsk) | daint_bit(0) | daint_bit(1));
    if (!enabled(0))
      listen(0);
  }

  void bus_reset() noexcept {
    for (std::size_t i = 0; i < eps_.size(); ++i)
      if (!is_in(i))
        regs_.wr(reg(i, dwc2::ep_ctl), control_of(i) | dwc2::epc_set_nak);
    regs_.wr(dwc2::reg_daintmsk, 0);
    for (std::size_t i = 1; i < eps_.size(); ++i) {
      disable(i);
      regs_.wr(reg(i, dwc2::ep_int), 0xFFFF'FFFFu);
      if (i > 1) {
        regs_.wr(reg(i, dwc2::ep_ctl), dwc2::epc_set_nak);
        eps_[i].open = false;
        eps_[i].halted = false;
        eps_[i].bounce.reset();
      }
    }
    regs_.wr(reg(0, dwc2::ep_int), 0xFFFF'FFFFu);
    set_address(0);
    for (std::size_t i = 0; i < eps_.size(); ++i)
      finish(i, usb_status::cancelled);
  }

  void service_endpoints() noexcept {
    // IN first: the status stage of a request that sent data, before the SETUP packet that follows it.
    for (std::size_t n = 0; n <= Endpoints; ++n)
      service(2 * n + 1);
    for (std::size_t n = 0; n <= Endpoints; ++n)
      service(2 * n);
  }

  void service(std::size_t i) noexcept {
    if (!handlers_ || (regs_.rd(dwc2::reg_daint) & regs_.rd(dwc2::reg_daintmsk) & daint_bit(i)) == 0)
      return;
    const std::uint32_t st = regs_.rd(reg(i, dwc2::ep_int));
    regs_.wr(reg(i, dwc2::ep_int), st);
    if (i == 0 && (st & dwc2::epi_setup) != 0) {
      setup_received();
      return;
    }
    if (!eps_[i].armed)
      return;
    if ((st & dwc2::epi_ahb_error) != 0) {
      disable(i);
      finish(i, usb_status::bus_error);
    } else if ((st & dwc2::epi_complete) != 0 && (i != 0 || (st & epi_setup_received) == 0)) {
      piece_done(i);
    }
  }

  void piece_done(std::size_t i) noexcept {
    regs_.barrier();
    const std::size_t rest = regs_.rd(reg(i, dwc2::ep_tsiz)) & (i < 2 ? 0x7Fu : 0x7'FFFFu);
    const std::size_t moved = rest < eps_[i].piece ? eps_[i].piece - rest : 0;
    const std::size_t size = eps_[i].reg.transfer().buffer.size();
    const std::size_t left = size - eps_[i].done;
    const std::size_t n = moved < left ? moved : left;
    if (!is_in(i)) {
      usb_transfer &t = eps_[i].reg.transfer();
      eps_[i].bounce.copy_out(0, t.buffer.subspan(eps_[i].done, n));
    }
    eps_[i].done += n;
    if (i == 0) // the packet ended the core's work here; the next SETUP packet may come at once
      listen(0);
    if (moved > left)
      finish(i, usb_status::babble);
    else if (eps_[i].done == size || (!is_in(i) && moved < eps_[i].piece))
      finish(i, usb_status::ok);
    else
      arm(i);
  }

  void setup_received() noexcept {
    regs_.barrier();
    // The core has moved its address past the packet, which is the last of up to three.
    const std::uint32_t next = regs_.rd(reg(0, dwc2::ep_dma)) - static_cast<std::uint32_t>(eps_[0].bounce.phys_at(0));
    const std::size_t end = next >= 8 && next <= setup_room ? next : 8;
    reloco::array<std::uint8_t, 8> raw{};
    eps_[0].bounce.copy_out(end - 8, raw.as_span());
    listen(0); // some versions of the core stop here, others go on after the packet: either way, room for three again
    // Whatever the previous request still wanted.
    disable(1);
    finish(1, usb_status::cancelled);
    finish(0, usb_status::cancelled);
    if (handlers_) {
      const usb_device_handlers h = *handlers_;
      h.setup(usb_setup_packet::from_bytes(raw));
    }
  }

  static constexpr std::uint32_t epi_setup_received = 1u << 15; // the "transfer" was a SETUP packet (3.00a and later)

  const Env &env_;
  dwc2::core<Env> regs_;
  dwc2_device_config cfg_;
  reloco::optional<usb_device_handlers> handlers_{}; ///< Set while on the bus.
  reloco::array<endpoint, 2 * (Endpoints + 1)> eps_{};
  usb_speed speed_ = usb_speed::full;
};

template <typename Env, std::size_t Endpoints> struct usb_device_traits<dwc2_udc<Env, Endpoints>> {
  using udc = dwc2_udc<Env, Endpoints>;
  static usb_device_limits limits(const udc &u) noexcept { return u.limits(); }
  static reloco::result<void> connect(udc &u, const usb_device_handlers &h RELOCO_LIFETIME_CAPTURE_BY(u)) noexcept {
    return u.connect(h);
  }
  static void disconnect(udc &u) noexcept { u.disconnect(); }
  static void set_address(udc &u, std::uint8_t a) noexcept { u.set_address(a); }
  static reloco::result<void> open(udc &u, const usb_pipe &p) noexcept { return u.open(p); }
  static void close(udc &u, const usb_pipe &p) noexcept { u.close(p); }
  static void set_halt(udc &u, const usb_pipe &p, bool h) noexcept { u.set_halt(p, h); }
  static bool halted(const udc &u, const usb_pipe &p) noexcept { return u.halted(p); }
  static reloco::result<void> submit(udc &u, usb_transfer &t RELOCO_LIFETIME_CAPTURE_BY(u)) noexcept {
    return u.submit(t);
  }
  static void cancel(udc &u, usb_transfer &t) noexcept { u.cancel(t); }
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
