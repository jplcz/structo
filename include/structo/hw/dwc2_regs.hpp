// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file dwc2_regs.hpp
 * @brief Registers of the Synopsys DesignWare USB 2.0 OTG core (DWC2), for its host mode (`dwc2_hcd.hpp`) and its
 * device mode (`dwc2_udc.hpp`).
 */

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

/** @brief PHY interface the core is wired to. */
enum class dwc2_phy : std::uint8_t {
  utmi_8bit,  ///< High-speed UTMI+, 8-bit data (60 MHz PHY clock).
  utmi_16bit, ///< High-speed UTMI+, 16-bit data (30 MHz PHY clock).
  ulpi,       ///< High-speed ULPI (60 MHz).
  fs_serial,  ///< Dedicated full-speed serial transceiver (48 MHz, no high speed).
};

namespace dwc2 {

// ---- register offsets (bytes from the start of the MMIO window) ----
inline constexpr std::size_t reg_gotgctl = 0x000;
inline constexpr std::size_t reg_gahbcfg = 0x008;
inline constexpr std::size_t reg_gusbcfg = 0x00C;
inline constexpr std::size_t reg_grstctl = 0x010;
inline constexpr std::size_t reg_gintsts = 0x014;
inline constexpr std::size_t reg_gintmsk = 0x018;
inline constexpr std::size_t reg_grxfsiz = 0x024;
inline constexpr std::size_t reg_gnptxfsiz = 0x028;
inline constexpr std::size_t reg_gsnpsid = 0x040;
inline constexpr std::size_t reg_ghwcfg2 = 0x048;
inline constexpr std::size_t reg_ghwcfg3 = 0x04C;
inline constexpr std::size_t reg_hptxfsiz = 0x100;
inline constexpr std::size_t reg_hcfg = 0x400;
inline constexpr std::size_t reg_hfir = 0x404;
inline constexpr std::size_t reg_hfnum = 0x408;
inline constexpr std::size_t reg_haint = 0x414;
inline constexpr std::size_t reg_haintmsk = 0x418;
inline constexpr std::size_t reg_hprt = 0x440;
inline constexpr std::size_t reg_hc_base = 0x500; ///< Channel n registers start at reg_hc_base + n * reg_hc_stride.
inline constexpr std::size_t reg_hc_stride = 0x20;
inline constexpr std::size_t hc_hcchar = 0x00;
inline constexpr std::size_t hc_hcsplt = 0x04;
inline constexpr std::size_t hc_hcint = 0x08;
inline constexpr std::size_t hc_hcintmsk = 0x0C;
inline constexpr std::size_t hc_hctsiz = 0x10;
inline constexpr std::size_t hc_hcdma = 0x14;

// GAHBCFG
inline constexpr std::uint32_t ahb_glbl_intr_msk = 1u << 0;
inline constexpr unsigned ahb_hbstlen_shift = 1;
inline constexpr std::uint32_t ahb_dma_en = 1u << 5;

// GUSBCFG
inline constexpr std::uint32_t usb_phyif16 = 1u << 3;
inline constexpr std::uint32_t usb_ulpi_utmi_sel = 1u << 4;
inline constexpr std::uint32_t usb_physel = 1u << 6;
inline constexpr std::uint32_t usb_srp_cap = 1u << 8;
inline constexpr std::uint32_t usb_hnp_cap = 1u << 9;
inline constexpr unsigned usb_trdtim_shift = 10;
inline constexpr std::uint32_t usb_trdtim_mask = 0xFu << usb_trdtim_shift;
inline constexpr std::uint32_t usb_force_host = 1u << 29;
inline constexpr std::uint32_t usb_force_device = 1u << 30;

// GRSTCTL
inline constexpr std::uint32_t rst_csftrst = 1u << 0;
inline constexpr std::uint32_t rst_rxfflsh = 1u << 4;
inline constexpr std::uint32_t rst_txfflsh = 1u << 5;
inline constexpr unsigned rst_txfnum_shift = 6;
inline constexpr std::uint32_t rst_ahbidle = 1u << 31;

// GINTSTS / GINTMSK
inline constexpr std::uint32_t int_curmod_host = 1u << 0;
inline constexpr std::uint32_t int_sof = 1u << 3;
inline constexpr std::uint32_t int_prtint = 1u << 24;
inline constexpr std::uint32_t int_hchint = 1u << 25;
inline constexpr std::uint32_t int_disconn = 1u << 29;
/// Read-only status bits (writing 1 has no effect); everything else in GINTSTS is write-1-to-clear.
inline constexpr std::uint32_t int_read_only =
    int_curmod_host | (1u << 4) | (1u << 5) | int_prtint | int_hchint | (1u << 26);

// GHWCFG2 / GHWCFG3
inline constexpr unsigned hw2_arch_shift = 3;
inline constexpr std::uint32_t hw2_arch_internal_dma = 2;
inline constexpr unsigned hw2_numhstchnl_shift = 14;
inline constexpr unsigned hw3_dfifo_depth_shift = 16;

// HCFG
inline constexpr std::uint32_t hcfg_fslspclksel_mask = 3u;
inline constexpr std::uint32_t hcfg_fslssupp = 1u << 2;

// HPRT
inline constexpr std::uint32_t prt_conn_sts = 1u << 0;
inline constexpr std::uint32_t prt_conn_det = 1u << 1;
inline constexpr std::uint32_t prt_ena = 1u << 2;
inline constexpr std::uint32_t prt_en_chng = 1u << 3;
inline constexpr std::uint32_t prt_ovrcurr_chng = 1u << 5;
inline constexpr std::uint32_t prt_rst = 1u << 8;
inline constexpr std::uint32_t prt_pwr = 1u << 12;
inline constexpr unsigned prt_spd_shift = 17;
/// Bits that clear when 1 is written (PrtEna: written 1 DISABLES the port): masked in every read-modify-write.
inline constexpr std::uint32_t prt_w1c = prt_conn_det | prt_ena | prt_en_chng | prt_ovrcurr_chng;

// HCCHAR
inline constexpr unsigned chr_epnum_shift = 11;
inline constexpr std::uint32_t chr_epdir_in = 1u << 15;
inline constexpr std::uint32_t chr_lspddev = 1u << 17;
inline constexpr unsigned chr_eptype_shift = 18;
inline constexpr std::uint32_t chr_mc_one = 1u << 20;
inline constexpr unsigned chr_devaddr_shift = 22;
inline constexpr std::uint32_t chr_oddfrm = 1u << 29;
inline constexpr std::uint32_t chr_chdis = 1u << 30;
inline constexpr std::uint32_t chr_chena = 1u << 31;

// HCINT / HCINTMSK
inline constexpr std::uint32_t hci_xfercompl = 1u << 0;
inline constexpr std::uint32_t hci_chhltd = 1u << 1;
inline constexpr std::uint32_t hci_ahberr = 1u << 2;
inline constexpr std::uint32_t hci_stall = 1u << 3;
inline constexpr std::uint32_t hci_nak = 1u << 4;
inline constexpr std::uint32_t hci_ack = 1u << 5;
inline constexpr std::uint32_t hci_nyet = 1u << 6;
inline constexpr std::uint32_t hci_xacterr = 1u << 7;
inline constexpr std::uint32_t hci_bblerr = 1u << 8;
inline constexpr std::uint32_t hci_frmovrun = 1u << 9;
inline constexpr std::uint32_t hci_datatglerr = 1u << 10;

// HCTSIZ
inline constexpr std::uint32_t tsiz_xfersize_mask = 0x7FFFFu;
inline constexpr unsigned tsiz_pktcnt_shift = 19;
inline constexpr std::uint32_t tsiz_pktcnt_mask = 0x3FFu;
inline constexpr unsigned tsiz_pid_shift = 29;
inline constexpr std::uint32_t tsiz_dopng = 1u << 31;
inline constexpr std::uint32_t pid_data0 = 0;
inline constexpr std::uint32_t pid_data2 = 1;
inline constexpr std::uint32_t pid_data1 = 2;
inline constexpr std::uint32_t pid_setup = 3; ///< MDATA for non-control endpoints, SETUP for control.

// Device mode. IN endpoint n has its registers at reg_in_base + n * reg_ep_stride, OUT endpoints at reg_out_base.
inline constexpr std::size_t reg_gotgint = 0x004;
inline constexpr std::size_t reg_ghwcfg1 = 0x044;
inline constexpr std::size_t reg_ghwcfg4 = 0x050;
inline constexpr std::size_t reg_dieptxf1 = 0x104; ///< Transmit FIFO n at reg_dieptxf1 + 4 * (n - 1).
inline constexpr std::size_t reg_dcfg = 0x800;
inline constexpr std::size_t reg_dctl = 0x804;
inline constexpr std::size_t reg_dsts = 0x808;
inline constexpr std::size_t reg_diepmsk = 0x810;
inline constexpr std::size_t reg_doepmsk = 0x814;
inline constexpr std::size_t reg_daint = 0x818;
inline constexpr std::size_t reg_daintmsk = 0x81C;
inline constexpr std::size_t reg_in_base = 0x900;
inline constexpr std::size_t reg_out_base = 0xB00;
inline constexpr std::size_t reg_ep_stride = 0x20;
inline constexpr std::size_t ep_ctl = 0x00;
inline constexpr std::size_t ep_int = 0x08;
inline constexpr std::size_t ep_tsiz = 0x10;
inline constexpr std::size_t ep_dma = 0x14;
inline constexpr std::size_t reg_pcgcctl = 0xE00;

inline constexpr std::uint32_t otg_session_end = 1u << 2;

inline constexpr unsigned hw2_numdeveps_shift = 10;
inline constexpr unsigned hw4_numineps_shift = 26;
inline constexpr std::uint32_t hw4_dedicated_fifos = 1u << 25;

inline constexpr std::uint32_t int_otg = 1u << 2;
inline constexpr std::uint32_t int_global_out_nak = 1u << 7;
inline constexpr std::uint32_t int_suspend = 1u << 11;
inline constexpr std::uint32_t int_reset = 1u << 12;
inline constexpr std::uint32_t int_enum_done = 1u << 13;
inline constexpr std::uint32_t int_in_ep = 1u << 18;
inline constexpr std::uint32_t int_out_ep = 1u << 19;
inline constexpr std::uint32_t int_wakeup = 1u << 31;

inline constexpr std::uint32_t dcfg_speed_mask = 3u;
inline constexpr std::uint32_t dcfg_speed_full = 1u; ///< Full speed on a high-speed PHY.
inline constexpr std::uint32_t dcfg_speed_full_serial = 3u;
inline constexpr std::uint32_t dcfg_nz_status_out = 1u << 2; ///< STALL a status stage that carries data.
inline constexpr unsigned dcfg_address_shift = 4;
inline constexpr std::uint32_t dcfg_address_mask = 0x7Fu << dcfg_address_shift;

inline constexpr std::uint32_t dctl_disconnect = 1u << 1;
inline constexpr std::uint32_t dctl_set_out_nak = 1u << 9;
inline constexpr std::uint32_t dctl_clear_out_nak = 1u << 10;

inline constexpr std::uint32_t epc_active = 1u << 15;
inline constexpr unsigned epc_type_shift = 18;
inline constexpr std::uint32_t epc_stall = 1u << 21;
inline constexpr unsigned epc_fifo_shift = 22;
inline constexpr std::uint32_t epc_clear_nak = 1u << 26;
inline constexpr std::uint32_t epc_set_nak = 1u << 27;
inline constexpr std::uint32_t epc_set_data0 = 1u << 28;
inline constexpr std::uint32_t epc_disable = 1u << 30;
inline constexpr std::uint32_t epc_enable = 1u << 31;
/** @brief Bits that act when written as 1: never written back from a read. */
inline constexpr std::uint32_t epc_actions =
    epc_clear_nak | epc_set_nak | epc_set_data0 | (1u << 29) | epc_disable | epc_enable;

inline constexpr std::uint32_t epi_complete = 1u << 0;
inline constexpr std::uint32_t epi_disabled = 1u << 1;
inline constexpr std::uint32_t epi_ahb_error = 1u << 2;
inline constexpr std::uint32_t epi_setup = 1u << 3;         ///< OUT endpoint 0: the SETUP stage is over.
inline constexpr std::uint32_t epi_nak_effective = 1u << 6; ///< IN endpoints.

inline constexpr unsigned tsiz0_setup_count_shift = 29;

/** @brief The core's registers, and the steps host and device mode share. */
template <typename Env> class RELOCO_POINTER core {
public:
  static constexpr unsigned spin_limit = 100000;

  explicit core(const Env &env RELOCO_LIFETIMEBOUND) noexcept : env_(env) {}
  [[nodiscard]] std::uint32_t rd(std::size_t off) const noexcept { return env_.read32(off); }
  void wr(std::size_t off, std::uint32_t v) const noexcept { env_.write32(off, v); }
  void barrier() const noexcept { env_.barrier(); }

  template <typename Pred> [[nodiscard]] static bool spin_until(Pred pred) noexcept {
    for (unsigned i = 0; i < spin_limit; ++i)
      if (pred())
        return true;
    return false;
  }
  /** @brief Waits (bounded) until all bits of @p mask at @p off are set, or clear. */
  [[nodiscard]] bool wait(std::size_t off, std::uint32_t mask, bool set) const noexcept {
    return spin_until([this, off, mask, set] { return (rd(off) & mask) == (set ? mask : 0u); });
  }

  /** @brief `error::unsupported_operation` unless this is a DWC2 core with Internal DMA. */
  [[nodiscard]] reloco::result<void> identify() const noexcept {
    const std::uint32_t id = rd(reg_gsnpsid) >> 16;
    if ((id != 0x4F54u && id != 0x5531u && id != 0x5532u) ||
        ((rd(reg_ghwcfg2) >> hw2_arch_shift) & 3u) != hw2_arch_internal_dma)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return {};
  }

  /** @brief Selects the PHY, with neither role forced. A reset must follow. */
  void select_phy(dwc2_phy phy) const noexcept {
    std::uint32_t usb = rd(reg_gusbcfg);
    usb &= ~(usb_phyif16 | usb_ulpi_utmi_sel | usb_physel | usb_trdtim_mask | usb_srp_cap | usb_hnp_cap |
             usb_force_device | usb_force_host);
    std::uint32_t trdtim = 9;
    switch (phy) {
    case dwc2_phy::utmi_8bit:
      break;
    case dwc2_phy::utmi_16bit:
      usb |= usb_phyif16;
      trdtim = 5;
      break;
    case dwc2_phy::ulpi:
      usb |= usb_ulpi_utmi_sel;
      break;
    case dwc2_phy::fs_serial:
      usb |= usb_physel;
      break;
    }
    wr(reg_gusbcfg, usb | (trdtim << usb_trdtim_shift));
  }

  /** @brief Soft reset; `error::timed_out` if it does not finish. */
  [[nodiscard]] reloco::result<void> reset() const noexcept {
    if (!wait(reg_grstctl, rst_ahbidle, true))
      return reloco::unexpected(reloco::error::timed_out);
    wr(reg_grstctl, rst_csftrst);
    if (!wait(reg_grstctl, rst_csftrst, false) || !wait(reg_grstctl, rst_ahbidle, true))
      return reloco::unexpected(reloco::error::timed_out);
    return {};
  }

  /** @brief Empties transmit FIFO @p n, or all of them with `all_fifos`. */
  static constexpr std::uint32_t all_fifos = 0x10;
  [[nodiscard]] bool flush_tx(std::uint32_t n) const noexcept {
    wr(reg_grstctl, rst_txfflsh | (n << rst_txfnum_shift));
    return wait(reg_grstctl, rst_txfflsh, false);
  }
  [[nodiscard]] bool flush_fifos() const noexcept {
    if (!flush_tx(all_fifos))
      return false;
    wr(reg_grstctl, rst_rxfflsh);
    return wait(reg_grstctl, rst_rxfflsh, false);
  }

private:
  const Env &env_;
};

} // namespace dwc2
} // namespace structo::hw
