// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv2.hpp
 * @brief `structo::arch::arm::gicv2`: a driver for the Arm GICv2 interrupt controller (and GICv1 with the
 * Security Extensions: the same registers), adapted to `structo::hw::irqc_ref`. The distributor and the CPU
 * interface are both memory-mapped, so the driver is the same on AArch32 and AArch64.
 *
 * It runs in the Secure world (TrustZone firmware, a TEE) or the Non-secure world (the REE), and on GICs with one
 * Security state; see `gic_common.hpp` for what each combination may do.
 *
 * @code
 * // QEMU virt: GICD at 0x0800'0000, GICC at 0x0801'0000; one window covering both.
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x0800'0000), 0x2'0000);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static structo::arch::arm::gicv2<288> gic(regs, 0x0, 0x1'0000);
 *
 * structo::arch::arm::gic::config cfg;
 * cfg.security = structo::arch::arm::gic::world::non_secure;
 * (void)gic.try_init(cfg);                 // boot CPU: distributor and this CPU's interface
 *
 * structo::hw::irqc_ref pic(gic);
 * auto uart = pic.map_intr(structo::hw::irq_map_data::from_gsi(33));   // SPI 1
 * (void)pic.setup_intr(*uart, {structo::hw::irq_trigger::level, structo::hw::irq_polarity::active_high}, on_uart);
 *
 * // From the IRQ (and FIQ) exception vector:
 * (void)gic.dispatch();                    // acknowledge, call handlers, end each interrupt
 * @endcode
 *
 * Secondary CPUs call `try_init_cpu(index)` once the boot CPU has run `try_init`; `index` is the logical CPU
 * number `assign_cpu`/`send_ipi` use. SGIs and PPIs (INTIDs 0..31) are banked per CPU: enabling, disabling or
 * configuring one acts on the calling CPU's copy.
 *
 * Interrupts are ended with `EOImode` 0: the write to `GICC_EOIR` drops the priority and deactivates. `dispatch()`
 * writes it after the handler returns, so a handler of a level-triggered source must quiet its device first.
 *
 * Not covered: the GICv2 virtualization extensions (`GICH`/`GICV`), split priority drop and deactivation, binary
 * point and preemption settings beyond the reset values.
 */

#include "gic_common.hpp"

#include "../../hw/irqc_ref.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>

namespace structo::arch::arm {

/** @brief What `gicv2::acknowledge` read: the raw `GICC_IAR` value (written back to end the interrupt). */
struct RELOCO_COPYABLE gicv2_ack {
  std::uint32_t raw = gic::spurious;

  [[nodiscard]] constexpr std::uint32_t intid() const noexcept { return raw & gic::gicc::iar_intid_mask; }
  /** @brief For an SGI: the CPU interface that sent it. */
  [[nodiscard]] constexpr std::uint32_t source_cpu() const noexcept {
    return (raw >> gic::gicc::iar_cpuid_shift) & gic::gicc::iar_cpuid_mask;
  }
  [[nodiscard]] constexpr bool is_spurious() const noexcept { return gic::is_special_intid(intid()); }
};

/**
 * @brief GICv2 driver. @tparam MaxIntids INTIDs with an `irq_source` (32..1020; INTIDs past it are still
 * acknowledged and ended, but have no handler). @tparam Sync barrier policy (`gic::native_sync`).
 * Neither copyable nor movable: `irqc_ref` and handlers hold its address.
 */
template <std::size_t MaxIntids = gic::max_intids, typename Sync = gic::native_sync> class RELOCO_OWNER gicv2 {
public:
  /** @brief The most CPU interfaces a GICv2 has. */
  static constexpr std::size_t max_cpus = 8;

  /** @param regs The register space. @param gicd_base, gicc_base Offsets of the distributor and CPU interface in
   * it. Touches no register; `try_init` does. */
  gicv2(io_space_ref<device_io_space> regs, std::uint64_t gicd_base, std::uint64_t gicc_base) noexcept
      : regs_(regs), dist_(regs, gicd_base), gicc_base_(gicc_base) {}

  gicv2(const gicv2 &) = delete;
  gicv2 &operator=(const gicv2 &) = delete;
  gicv2(gicv2 &&) = delete;
  gicv2 &operator=(gicv2 &&) = delete;

  /**
   * @brief Boot CPU: reads the distributor's size and Security support, initializes it (if
   * `cfg.init_distributor`), then this CPU's banked interrupts and CPU interface as logical CPU @p cpu.
   * Fails with `error::not_found` if the distributor does not identify as GICv1/v2.
   */
  [[nodiscard]] reloco::result<void> try_init(const gic::config &cfg, std::size_t cpu = 0) noexcept {
    cfg_ = cfg;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pidr2, dist_.read32(gic::gicd::pidr2_v2));
    const std::uint32_t rev = gic::gicd::arch_rev(pidr2);
    if (rev != 1 && rev != 2)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t typer, dist_.read32(gic::gicd::typer));
    lines_ = gic::gicd::lines_from_typer(typer);
    mode_ = gic::detail::mode_of(cfg.security, (typer & gic::gicd::typer_security_extn) != 0);
    initialized_ = true;
    if (cfg.init_distributor)
      RELOCO_RETURN_IF_ERROR(init_distributor());
    return try_init_cpu(cpu);
  }

  /** @brief Secondary CPU (after `try_init` on the boot CPU): this CPU's banked interrupts and CPU interface, as
   * logical CPU @p cpu (below 8). */
  [[nodiscard]] reloco::result<void> try_init_cpu(std::size_t cpu) noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (cpu >= max_cpus)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_ASSIGN_OR_RETURN(std::uint8_t mask, current_cpu_mask());
    cpu_masks_[cpu] = mask;
    RELOCO_RETURN_IF_ERROR(dist_.reset_word(0, group1_by_default(), false, base_priority()));
    RELOCO_RETURN_IF_ERROR(write_gicc(gic::gicc::pmr, 0xFF));
    return write_gicc(gic::gicc::ctlr, cpu_interface_ctlr());
  }

  /** @brief Turns this CPU's interface off (before powering it down). */
  [[nodiscard]] reloco::result<void> try_disable_cpu() noexcept { return write_gicc(gic::gicc::ctlr, 0); }

  // ------------------------------------------------------------------
  // What the GIC is
  // ------------------------------------------------------------------

  /** @brief INTIDs the distributor implements (after `try_init`). */
  [[nodiscard]] std::uint32_t lines() const noexcept { return lines_; }
  /** @brief Whether the GIC has two Security states (the Security Extensions). */
  [[nodiscard]] bool two_security_states() const noexcept { return mode_ != gic::detail::mode::single; }
  [[nodiscard]] const gic::config &settings() const & noexcept RELOCO_LIFETIMEBOUND { return cfg_; }
  [[nodiscard]] const gic::config &settings() const && = delete;

  // ------------------------------------------------------------------
  // Per INTID (SGIs and PPIs: the calling CPU's copy)
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t intid, bool enabled) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.set_enabled(intid, enabled);
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.enabled(intid);
  }
  /** @brief Makes @p intid pending (or not) by software. SGIs cannot be made pending this way (`send_sgi`). */
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t intid, bool pending) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (intid < gic::sgi_count)
      return reloco::unexpected(reloco::error::invalid_argument);
    return dist_.set_pending(intid, pending);
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.pending(intid);
  }
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t intid, std::uint8_t priority) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.set_priority(intid, priority);
  }
  [[nodiscard]] reloco::result<std::uint8_t> priority(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.priority(intid);
  }
  /** @brief Level (high) or edge (rising); `conform` leaves it. Active-low fails with `error::invalid_argument`. */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t intid, hw::irq_config cfg) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    RELOCO_ASSIGN_OR_RETURN(const gic::detail::trigger_request t, gic::detail::trigger_from_config(cfg));
    if (t == gic::detail::trigger_request::leave)
      return {};
    return dist_.set_edge(intid, t == gic::detail::trigger_request::edge);
  }

  /**
   * @brief Puts @p intid in a group: `gic::group0` or `gic::group1_non_secure`. Only the Secure world of a GIC
   * with two Security states, or a GIC with one, can; in the Non-secure world anything but `group1_non_secure`
   * fails with `error::permission_denied`. `gic::group1_secure` does not exist on GICv2 (`invalid_argument`).
   */
  [[nodiscard]] reloco::result<void> set_group(std::uint32_t intid, hw::irq_security_domain domain) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (domain != gic::group0 && domain != gic::group1_non_secure)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (mode_ == gic::detail::mode::non_secure)
      return domain == gic::group1_non_secure ? reloco::result<void>{}
                                              : reloco::unexpected(reloco::error::permission_denied);
    return dist_.set_group(intid, domain == gic::group1_non_secure, false, false);
  }
  /** @brief The group of @p intid. In the Non-secure world every visible interrupt reads as Group 1. */
  [[nodiscard]] reloco::result<hw::irq_security_domain> group(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (mode_ == gic::detail::mode::non_secure)
      return gic::group1_non_secure;
    return dist_.group(intid, false);
  }

  /** @brief Routes SPI @p intid to logical CPU @p cpu (one that ran `try_init`/`try_init_cpu`). SGIs and PPIs
   * are not routed (`error::invalid_argument`). */
  [[nodiscard]] reloco::result<void> set_target(std::uint32_t intid, std::size_t cpu) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (intid < gic::spi_base)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (cpu >= max_cpus || cpu_masks_[cpu] == 0)
      return reloco::unexpected(reloco::error::not_found);
    return dist_.write8(gic::gicd::itargetsr + intid, cpu_masks_[cpu]);
  }
  /** @brief Routes SPI @p intid to the calling CPU. */
  [[nodiscard]] reloco::result<void> route_to_current(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (intid < gic::spi_base)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t mask, current_cpu_mask());
    return dist_.write8(gic::gicd::itargetsr + intid, mask);
  }

  /** @brief The group the driver's world gives a source it sets up (`irqc_ref::setup_intr`): Group 0 in the
   * Secure world and with one Security state, Non-secure Group 1 in the Non-secure world. */
  [[nodiscard]] hw::irq_security_domain own_group() const noexcept {
    return mode_ == gic::detail::mode::non_secure ? gic::group1_non_secure : gic::group0;
  }
  /** @brief The configured priority for interrupts of @p domain. */
  [[nodiscard]] std::uint8_t default_priority(hw::irq_security_domain domain) const noexcept {
    return (mode_ == gic::detail::mode::secure && domain == gic::group0) ? cfg_.secure_priority
                                                                         : cfg_.non_secure_priority;
  }
  /** @brief Puts @p intid in `own_group()` with that group's priority; returns the group. */
  [[nodiscard]] reloco::result<hw::irq_security_domain> claim(std::uint32_t intid) noexcept {
    const hw::irq_security_domain domain = own_group();
    RELOCO_RETURN_IF_ERROR(set_group(intid, domain));
    RELOCO_RETURN_IF_ERROR(set_priority(intid, default_priority(domain)));
    return domain;
  }

  /**
   * @brief Sends SGI @p sgi (0..15) to the logical CPUs in @p targets (bitmask words, CPU `i` in word `i / 64`;
   * CPUs that never ran `try_init`/`try_init_cpu` are skipped). @p domain is the group the SGI must be in: from
   * the Secure world, `group1_non_secure` sets `NSATT` (the SGI is sent only to CPUs where it is Group 1); from the
   * Non-secure world only `group1_non_secure` is accepted.
   */
  [[nodiscard]] reloco::result<void> send_sgi(std::uint32_t sgi, reloco::span<const std::uint64_t> targets,
                                              hw::irq_security_domain domain) noexcept {
    if (sgi >= gic::sgi_count)
      return reloco::unexpected(reloco::error::out_of_range);
    if (domain != gic::group0 && domain != gic::group1_non_secure)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (mode_ == gic::detail::mode::non_secure && domain != gic::group1_non_secure)
      return reloco::unexpected(reloco::error::permission_denied);
    std::uint32_t list = 0;
    for (std::size_t cpu = 0; cpu < max_cpus; ++cpu)
      if (gic::detail::mask_has(targets, cpu))
        list |= cpu_masks_[cpu];
    if (list == 0)
      return {};
    std::uint32_t value = gic::gicd::sgir_filter_list | (list << gic::gicd::sgir_targets_shift) | sgi;
    if (mode_ == gic::detail::mode::secure && domain == gic::group1_non_secure)
      value |= gic::gicd::sgir_nsatt;
    Sync::before_sgi();
    return dist_.write32(gic::gicd::sgir, value);
  }
  /** @brief Sends SGI @p sgi to the calling CPU only, in the driver's own group. */
  [[nodiscard]] reloco::result<void> send_sgi_to_self(std::uint32_t sgi) noexcept {
    if (sgi >= gic::sgi_count)
      return reloco::unexpected(reloco::error::out_of_range);
    std::uint32_t value = gic::gicd::sgir_filter_self | sgi;
    if (mode_ == gic::detail::mode::secure && own_group() == gic::group1_non_secure)
      value |= gic::gicd::sgir_nsatt;
    Sync::before_sgi();
    return dist_.write32(gic::gicd::sgir, value);
  }

  // ------------------------------------------------------------------
  // Handling interrupts
  // ------------------------------------------------------------------

  /**
   * @brief Acknowledges the highest-priority pending interrupt this CPU may take (`GICC_IAR`). In the Secure world
   * of a GIC with two Security states that is Group 0 only: a pending Group 1 interrupt belongs to the Non-secure
   * world and reads as spurious (1022). In the Non-secure world it is Group 1; with one Security state, both groups
   * (`AckCtl`).
   */
  [[nodiscard]] reloco::result<gicv2_ack> acknowledge() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t raw, read_gicc(gic::gicc::iar));
    return gicv2_ack{raw};
  }
  /** @brief Ends an interrupt `acknowledge` returned (a no-op for a spurious one). */
  [[nodiscard]] reloco::result<void> end_of_interrupt(gicv2_ack ack) noexcept {
    if (ack.is_spurious())
      return {};
    return write_gicc(gic::gicc::eoir, ack.raw);
  }

  /** @brief Acknowledges, handles and ends interrupts until none is pending; call from the IRQ and FIQ vectors.
   * At most @p limit interrupts are taken in one call, so a source that keeps firing cannot hold the CPU. */
  gic::dispatch_result dispatch(std::uint32_t limit = 64) noexcept {
    gic::dispatch_result out;
    for (std::uint32_t i = 0; i < limit; ++i) {
      auto ack = acknowledge();
      if (!ack || ack->is_spurious())
        break;
      if (lines_table_.dispatch(ack->intid()))
        ++out.handled;
      else
        ++out.unhandled;
      (void)end_of_interrupt(*ack);
    }
    return out;
  }

  // ------------------------------------------------------------------
  // For irqc_ref
  // ------------------------------------------------------------------

  /** @brief The `irq_source` of @p intid (`error::not_found` past `MaxIntids` or the implemented lines). */
  [[nodiscard]] reloco::result<std::reference_wrapper<hw::irq_source>>
  source(std::uint32_t intid) & noexcept RELOCO_LIFETIMEBOUND {
    if (intid >= lines_)
      return reloco::unexpected(reloco::error::not_found);
    return lines_table_.try_get(intid);
  }
  [[nodiscard]] gic::detail::line_table<MaxIntids> &table() & noexcept RELOCO_LIFETIMEBOUND { return lines_table_; }

  [[nodiscard]] reloco::result<hw::irqc_capabilities> capabilities() const noexcept {
    hw::irqc_capabilities c;
    c.max_sources = lines_ < MaxIntids ? lines_ : static_cast<std::uint32_t>(MaxIntids);
    c.supports_fdt_mapping = true;
    c.supports_gsi_mapping = true;
    c.supports_affinity = true;
    c.supports_security_domains = mode_ != gic::detail::mode::non_secure;
    c.supports_ipi = true;
    c.supports_percpu_sources = true;
    return c;
  }

private:
  [[nodiscard]] reloco::result<void> check(std::uint32_t intid) const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (intid >= lines_)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }

  /** The Secure world leaves every interrupt to the Non-secure world until it claims one; with one Security
   * state everything starts in Group 0. (Non-secure writes to IGROUPR are ignored.) */
  [[nodiscard]] bool group1_by_default() const noexcept { return mode_ != gic::detail::mode::single; }
  [[nodiscard]] std::uint8_t base_priority() const noexcept { return cfg_.non_secure_priority; }

  [[nodiscard]] bool group0_fiq() const noexcept {
    switch (cfg_.group0) {
    case gic::group0_signal::fiq:
      return true;
    case gic::group0_signal::irq:
      return false;
    case gic::group0_signal::automatic:
      break;
    }
    return mode_ == gic::detail::mode::secure;
  }

  [[nodiscard]] std::uint32_t cpu_interface_ctlr() const noexcept {
    namespace c = gic::gicc;
    switch (mode_) {
    case gic::detail::mode::non_secure:
      return c::ctlr_ns_enable_grp1 | c::ctlr_ns_fiq_byp_dis_grp1 | c::ctlr_ns_irq_byp_dis_grp1;
    case gic::detail::mode::secure:
      // Group 1 is enabled by the Non-secure world itself, through its view of this register.
      return c::ctlr_s_enable_grp0 | (group0_fiq() ? c::ctlr_s_fiq_en : 0) | c::ctlr_s_fiq_byp_dis_grp0 |
             c::ctlr_s_irq_byp_dis_grp0 | c::ctlr_s_fiq_byp_dis_grp1 | c::ctlr_s_irq_byp_dis_grp1;
    case gic::detail::mode::single:
      break;
    }
    return c::ctlr_s_enable_grp0 | c::ctlr_s_enable_grp1 | c::ctlr_s_ack_ctl | (group0_fiq() ? c::ctlr_s_fiq_en : 0) |
           c::ctlr_s_fiq_byp_dis_grp0 | c::ctlr_s_irq_byp_dis_grp0 | c::ctlr_s_fiq_byp_dis_grp1 |
           c::ctlr_s_irq_byp_dis_grp1;
  }

  [[nodiscard]] reloco::result<void> init_distributor() noexcept {
    RELOCO_RETURN_IF_ERROR(dist_.write32(gic::gicd::ctlr, 0));
    RELOCO_ASSIGN_OR_RETURN(std::uint8_t mask, current_cpu_mask());
    const std::uint32_t mask4 = 0x01010101u * mask;
    for (std::uint32_t word = 1; word < lines_ / 32; ++word) {
      RELOCO_RETURN_IF_ERROR(dist_.reset_word(word, group1_by_default(), false, base_priority()));
      for (std::uint32_t i = 0; i < 8; ++i)
        RELOCO_RETURN_IF_ERROR(dist_.write32(gic::gicd::itargetsr + word * 32 + i * 4, mask4));
    }
    const std::uint32_t enable = mode_ == gic::detail::mode::non_secure
                                     ? gic::gicd::ctlr_v2_ns_enable
                                     : gic::gicd::ctlr_v2_enable_grp0 | gic::gicd::ctlr_v2_enable_grp1;
    return dist_.write32(gic::gicd::ctlr, enable);
  }

  /** The calling CPU's interface bit: `GICD_ITARGETSR0..7` read back it alone. A uniprocessor GIC may read as
   * zero; it is CPU interface 0. */
  [[nodiscard]] reloco::result<std::uint8_t> current_cpu_mask() const noexcept {
    for (std::uint32_t i = 0; i < 32; i += 4) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, dist_.read32(gic::gicd::itargetsr + i));
      const std::uint32_t m = v | (v >> 8) | (v >> 16) | (v >> 24);
      if ((m & 0xFF) != 0)
        return static_cast<std::uint8_t>(m & 0xFF);
    }
    return std::uint8_t{1};
  }

  [[nodiscard]] reloco::result<std::uint32_t> read_gicc(std::uint32_t offset) const noexcept {
    return regs_.read(io_address<std::uint32_t, device_io_space>{gicc_base_ + offset});
  }
  [[nodiscard]] reloco::result<void> write_gicc(std::uint32_t offset, std::uint32_t value) const noexcept {
    return regs_.write(io_address<std::uint32_t, device_io_space>{gicc_base_ + offset}, value);
  }

  io_space_ref<device_io_space> regs_;
  gic::detail::intid_regs dist_;
  std::uint64_t gicc_base_;
  gic::config cfg_{};
  gic::detail::mode mode_ = gic::detail::mode::single;
  std::uint32_t lines_ = 0;
  bool initialized_ = false;
  reloco::array<std::uint8_t, max_cpus> cpu_masks_{};
  gic::detail::line_table<MaxIntids> lines_table_;
};

} // namespace structo::arch::arm

/** @brief `irqc_ref` support for `gicv2`: see `gic::detail::irqc_glue`. */
template <std::size_t MaxIntids, typename Sync>
struct structo::hw::irqc_traits<structo::arch::arm::gicv2<MaxIntids, Sync>>
    : structo::arch::arm::gic::detail::irqc_glue<structo::arch::arm::gicv2<MaxIntids, Sync>> {};
