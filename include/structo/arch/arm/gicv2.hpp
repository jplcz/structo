// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv2.hpp
 * @brief `structo::arch::arm::gicv2`: a driver for the Arm GICv2 interrupt controller (and GICv1 with the
 * Security Extensions: the same registers), adapted to `structo::hw::irqc_ref`. The distributor and the CPU
 * interface are both memory-mapped, so the driver is the same on AArch32 and AArch64.
 *
 * It runs in the Secure world (TrustZone firmware, a TEE) or the Non-secure world (the REE), and on GICs with one
 * Security state; see `gic_common.hpp` for what each combination may do. A guest drives its virtual CPU interface
 * (`GICV_*`, the layout of `GICC_*`) with the same class, `config::init_distributor` and `config::init_private`
 * false; the hypervisor's side is `gicv2_hyp.hpp`.
 *
 * @code
 * // QEMU virt: GICD at 0x0800'0000, GICC at 0x0801'0000; one window covering both.
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x0800'0000), 0x2'0000);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static structo::arch::arm::gicv2<> gic(regs, 0x0, 0x1'0000);
 *
 * auto info = gic.probe();                              // what the distributor implements
 * static structo::arch::arm::gic::line lines[1020];      // or allocate info->lines entries
 *
 * structo::arch::arm::gic::config cfg;
 * cfg.security = structo::arch::arm::gic::world::non_secure;
 * (void)gic.try_init(cfg, reloco::span<structo::arch::arm::gic::line>(lines, info->lines));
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
 * Interrupts end after their handler returns, so a handler of a level-triggered source must quiet its device first,
 * or call `defer_to_thread()` and finish later with `complete_deferred`. With `config::split_eoi` the priority drop
 * (`GICC_EOIR`) and the deactivation (`GICC_DIR`) are separate steps (see `gic_common.hpp`).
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
struct gicv2_ack {
  std::uint32_t raw = gic::spurious;

  [[nodiscard]] constexpr std::uint32_t intid() const noexcept { return raw & gic::gicc::iar_intid_mask; }
  /** @brief For an SGI: the CPU interface that sent it. */
  [[nodiscard]] constexpr std::uint32_t source_cpu() const noexcept {
    return (raw >> gic::gicc::iar_cpuid_shift) & gic::gicc::iar_cpuid_mask;
  }
  [[nodiscard]] constexpr bool is_spurious() const noexcept { return gic::is_special_intid(intid()); }
};

/** @brief What `gicv2::probe` found. */
struct gicv2_info {
  std::uint32_t lines = 0;    ///< INTIDs 0 .. lines - 1: the size of the `gic::line` array `try_init` wants.
  std::uint32_t cpus = 0;     ///< CPU interfaces (`GICD_TYPER.CPUNumber + 1`).
  std::uint32_t revision = 0; ///< Architecture revision: 1 or 2.
  bool two_security_states = false;
};

/**
 * @brief GICv2 driver. @tparam Sync barrier policy (`gic::native_sync`). Neither copyable nor movable: `irqc_ref`
 * and handlers hold its address.
 */
template <typename Sync = gic::native_sync> class RELOCO_OWNER gicv2 {
public:
  /** @brief The most CPU interfaces a GICv2 has. */
  static constexpr std::size_t max_cpus = 8;

  /** @param regs The register space. @param gicd_base, gicc_base Offsets of the distributor and CPU interface (or,
   * for a guest, the virtual CPU interface) in it. Touches no register; `probe`/`try_init` do. */
  gicv2(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t gicd_base,
        std::uint64_t gicc_base) noexcept
      : regs_(regs), dist_(regs, gicd_base), gicc_base_(gicc_base) {}

  gicv2(const gicv2 &) = delete;
  gicv2 &operator=(const gicv2 &) = delete;
  gicv2(gicv2 &&) = delete;
  gicv2 &operator=(gicv2 &&) = delete;

  /** @brief Reads what the distributor implements. Fails with `error::not_found` if it is not a GICv1/v2. */
  [[nodiscard]] reloco::result<gicv2_info> probe() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pidr2, dist_.read32(gic::gicd::pidr2_v2));
    const std::uint32_t rev = gic::gicd::arch_rev(pidr2);
    if (rev != 1 && rev != 2)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t typer, dist_.read32(gic::gicd::typer));
    gicv2_info info;
    info.lines = gic::gicd::lines_from_typer(typer);
    info.cpus = ((typer >> gic::gicd::typer_cpu_number_shift) & gic::gicd::typer_cpu_number_mask) + 1;
    info.revision = rev;
    info.two_security_states = (typer & gic::gicd::typer_security_extn) != 0;
    return info;
  }

  /**
   * @brief Boot CPU: probes, binds @p lines (one per INTID from 0, `probe().lines` of them for every INTID to have
   * a source), initializes the distributor (if `cfg.init_distributor`), then this CPU's banked interrupts and CPU
   * interface as logical CPU @p cpu. Fails with `error::not_found` if the distributor is not a GICv1/v2.
   */
  [[nodiscard]] reloco::result<void> try_init(const gic::config &cfg,
                                              reloco::span<gic::line> lines RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                              std::size_t cpu = 0) noexcept {
    cfg_ = cfg;
    RELOCO_ASSIGN_OR_RETURN(const gicv2_info info, probe());
    info_ = info;
    mode_ = gic::detail::mode_of(cfg.security, info.two_security_states);
    table_.bind(lines, gic::detail::intid_map{info.lines, 0, 0});
    initialized_ = true;
    if (cfg.init_distributor)
      RELOCO_RETURN_IF_ERROR(init_distributor());
    return try_init_cpu(cpu);
  }

  /** @brief Secondary CPU (after `try_init` on the boot CPU): this CPU's banked interrupts (if `init_private`) and
   * CPU interface, as logical CPU @p cpu (below 8). */
  [[nodiscard]] reloco::result<void> try_init_cpu(std::size_t cpu) noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (cpu >= max_cpus)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_ASSIGN_OR_RETURN(std::uint8_t mask, current_cpu_mask());
    cpu_masks_[cpu] = mask;
    if (cfg_.init_private)
      RELOCO_RETURN_IF_ERROR(dist_.reset_word(0, group1_by_default(), false, base_priority(), true));
    RELOCO_RETURN_IF_ERROR(write_gicc(gic::gicc::pmr, 0xFF));
    return write_gicc(gic::gicc::ctlr, cpu_interface_ctlr());
  }

  /** @brief Turns this CPU's interface off (before powering it down). */
  [[nodiscard]] reloco::result<void> try_disable_cpu() noexcept { return write_gicc(gic::gicc::ctlr, 0); }

  // ------------------------------------------------------------------
  // Suspend, resume and CPU hotplug (see gic_common.hpp)
  // ------------------------------------------------------------------

  /** @brief Words `save_cpu`/`restore_cpu` use: the calling CPU's banked SGIs and PPIs. */
  static constexpr std::size_t cpu_context_words = gic::detail::word_context::words(false);
  /** @brief Words `save_distributor`/`restore_distributor` use (after `try_init`). */
  [[nodiscard]] std::size_t distributor_context_words() const noexcept {
    return 1 + (info_.lines / 32 - 1) * (gic::detail::word_context::words(false) + 8);
  }

  /** @brief System suspend: saves the distributor (SPIs, their targets, `GICD_CTLR`) into @p words. */
  [[nodiscard]] reloco::result<void> save_distributor(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_ready());
    gic::detail::context_cursor<std::uint32_t> c(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, dist_.read32(gic::gicd::ctlr));
    RELOCO_RETURN_IF_ERROR(c.put(ctlr));
    for (std::uint32_t w = 1; w < info_.lines / 32; ++w) {
      RELOCO_RETURN_IF_ERROR(gic::detail::word_context::save(dist_, gic::detail::classic_offsets, w, false, c));
      for (std::uint32_t i = 0; i < 8; ++i) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t t, dist_.read32(gic::gicd::itargetsr + w * 32 + i * 4));
        RELOCO_RETURN_IF_ERROR(c.put(t));
      }
    }
    return {};
  }
  /** @brief Resume: writes back what `save_distributor` saved, the distributor disabled meanwhile. */
  [[nodiscard]] reloco::result<void> restore_distributor(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_RETURN_IF_ERROR(check_ready());
    gic::detail::context_cursor<const std::uint32_t> c(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, c.get());
    RELOCO_RETURN_IF_ERROR(dist_.write32(gic::gicd::ctlr, 0));
    for (std::uint32_t w = 1; w < info_.lines / 32; ++w) {
      RELOCO_RETURN_IF_ERROR(
          gic::detail::word_context::restore(dist_, gic::detail::classic_offsets, w, false, false, c));
      for (std::uint32_t i = 0; i < 8; ++i) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t t, c.get());
        RELOCO_RETURN_IF_ERROR(dist_.write32(gic::gicd::itargetsr + w * 32 + i * 4, t));
      }
    }
    return dist_.write32(gic::gicd::ctlr, ctlr);
  }

  /** @brief CPU going offline (or suspend): saves the calling CPU's banked SGIs and PPIs into @p words; follow with
   * `try_disable_cpu`. */
  [[nodiscard]] reloco::result<void> save_cpu(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_ready());
    gic::detail::context_cursor<std::uint32_t> c(words);
    return gic::detail::word_context::save(dist_, gic::detail::classic_offsets, 0, false, c);
  }
  /** @brief CPU back online (or resume), on that CPU: writes back its banked SGIs and PPIs and re-initializes its
   * CPU interface. */
  [[nodiscard]] reloco::result<void> restore_cpu(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_RETURN_IF_ERROR(check_ready());
    gic::detail::context_cursor<const std::uint32_t> c(words);
    RELOCO_RETURN_IF_ERROR(gic::detail::word_context::restore(dist_, gic::detail::classic_offsets, 0, false, true, c));
    RELOCO_RETURN_IF_ERROR(write_gicc(gic::gicc::pmr, 0xFF));
    return write_gicc(gic::gicc::ctlr, cpu_interface_ctlr());
  }

  // ------------------------------------------------------------------
  // What the GIC is
  // ------------------------------------------------------------------

  /** @brief What `try_init` probed. */
  [[nodiscard]] const gicv2_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const gicv2_info &info() const && = delete;
  /** @brief INTIDs the distributor implements (after `try_init`). */
  [[nodiscard]] std::uint32_t lines() const noexcept { return info_.lines; }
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
  /** @brief Activates or deactivates @p intid through the distributor (`GICD_ISACTIVER`/`ICACTIVER`). */
  [[nodiscard]] reloco::result<void> set_active(std::uint32_t intid, bool active) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.set_active(intid, active);
  }
  [[nodiscard]] reloco::result<bool> active(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.active(intid);
  }
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t intid, std::uint8_t priority) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.set_priority(intid, priority);
  }
  [[nodiscard]] reloco::result<std::uint8_t> priority(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    return dist_.priority(intid);
  }
  /** @brief Level (high) or edge (rising); `conform` leaves it. Active-low fails with `error::invalid_argument`.
   * SGIs are always edge-triggered: left alone. */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t intid, hw::irq_config cfg) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    RELOCO_ASSIGN_OR_RETURN(const gic::detail::trigger_request t, gic::detail::trigger_from_config(cfg));
    if (t == gic::detail::trigger_request::leave || intid < gic::sgi_count)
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

  /** @brief Whether @p intid is routed to CPUs (an SPI). */
  [[nodiscard]] bool routable(std::uint32_t intid) const noexcept {
    return intid >= gic::spi_base && intid < info_.lines;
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
  /** @brief Ends an interrupt `acknowledge` returned (a no-op for a spurious one): `GICC_EOIR`, which with
   * `split_eoi` only drops the running priority. */
  [[nodiscard]] reloco::result<void> end_of_interrupt(gicv2_ack ack) noexcept {
    if (ack.is_spurious())
      return {};
    return write_gicc(gic::gicc::eoir, ack.raw);
  }
  /** @brief With `split_eoi`: deactivates an interrupt whose priority was dropped (`GICC_DIR`). */
  [[nodiscard]] reloco::result<void> deactivate(gicv2_ack ack) noexcept {
    if (ack.is_spurious())
      return {};
    if (!cfg_.split_eoi)
      return reloco::unexpected(reloco::error::invalid_argument);
    return write_gicc(gic::gicc::dir, ack.raw);
  }
  /** @brief From a handler running under `dispatch()`: the rest of the work runs later (in a thread); the interrupt
   * must not fire again until `complete_deferred`. EOImode 0 masks it before ending it; with `split_eoi` it is only
   * priority-dropped and stays active. */
  void defer_to_thread() noexcept { defer_ = deferral::thread; }
  /** @brief From a handler running under `dispatch()` with `split_eoi`: leave this interrupt active; whoever takes
   * it over deactivates it (`deactivate`, `set_active`, or a guest through a hardware list register). */
  void defer_deactivation() noexcept {
    if (cfg_.split_eoi)
      defer_ = deferral::deactivation;
  }
  /** @brief The thread an interrupt was deferred to is done: unmask it (EOImode 0; only if @p unmask, so a source
   * disabled meanwhile stays so) or deactivate it through the distributor (EOImode 1; from any CPU for SPIs, on the
   * CPU that took it for SGIs and PPIs). */
  [[nodiscard]] reloco::result<void> complete_deferred(std::uint32_t intid, bool unmask = true) noexcept {
    if (cfg_.split_eoi)
      return set_active(intid, false);
    return unmask ? set_enabled(intid, true) : reloco::result<void>{};
  }
  /** @brief For a caller's own dispatch loop (`irqc_ref::pre_ithread`): masks @p intid before it is ended, in
   * EOImode 0. With `split_eoi` the interrupt stays active instead, so nothing is done. */
  [[nodiscard]] reloco::result<void> mask_for_thread(std::uint32_t intid) noexcept {
    if (cfg_.split_eoi)
      return {};
    return set_enabled(intid, false);
  }

  /** @brief Acknowledges, handles and ends interrupts until none is pending; call from the IRQ and FIQ vectors.
   * At most @p limit interrupts are taken in one call, so a source that keeps firing cannot hold the CPU. */
  gic::dispatch_result dispatch(std::uint32_t limit = 64) noexcept {
    gic::dispatch_result out;
    for (std::uint32_t i = 0; i < limit; ++i) {
      auto ack = acknowledge();
      if (!ack || ack->is_spurious())
        break;
      defer_ = deferral::none;
      if (table_.dispatch(ack->intid()))
        ++out.handled;
      else
        ++out.unhandled;
      if (defer_ == deferral::thread && !cfg_.split_eoi)
        (void)set_enabled(ack->intid(), false);
      (void)end_of_interrupt(*ack);
      if (cfg_.split_eoi && defer_ == deferral::none)
        (void)deactivate(*ack);
    }
    defer_ = deferral::none;
    return out;
  }

  // ------------------------------------------------------------------
  // For irqc_ref
  // ------------------------------------------------------------------

  /** @brief The `irq_source` of @p intid (`error::not_found` for an INTID without one). */
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>>
  source(std::uint32_t intid) & noexcept RELOCO_LIFETIMEBOUND {
    return table_.try_get(intid);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t) && = delete;
  /** @brief GICv2 has no MSIs of its own: `error::unsupported_operation`. */
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> msi_source(std::uint32_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }

  [[nodiscard]] reloco::result<hw::irqc_capabilities> capabilities() const noexcept {
    hw::irqc_capabilities c;
    c.max_sources = table_.sources();
    c.supports_fdt_mapping = true;
    c.supports_gsi_mapping = true;
    c.supports_affinity = true;
    c.supports_security_domains = mode_ != gic::detail::mode::non_secure;
    c.supports_ipi = true;
    c.supports_percpu_sources = true;
    return c;
  }

private:
  enum class deferral : std::uint8_t { none, thread, deactivation };

  [[nodiscard]] reloco::result<void> check_ready() const noexcept {
    return initialized_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::invalid_argument);
  }
  [[nodiscard]] reloco::result<void> check(std::uint32_t intid) const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (intid >= info_.lines)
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
    const bool split = cfg_.split_eoi;
    switch (mode_) {
    case gic::detail::mode::non_secure:
      return c::ctlr_ns_enable_grp1 | c::ctlr_ns_fiq_byp_dis_grp1 | c::ctlr_ns_irq_byp_dis_grp1 |
             (split ? c::ctlr_ns_eoimode_ns : 0);
    case gic::detail::mode::secure:
      // Group 1 is enabled by the Non-secure world itself, through its view of this register.
      return c::ctlr_s_enable_grp0 | (group0_fiq() ? c::ctlr_s_fiq_en : 0) | c::ctlr_s_fiq_byp_dis_grp0 |
             c::ctlr_s_irq_byp_dis_grp0 | c::ctlr_s_fiq_byp_dis_grp1 | c::ctlr_s_irq_byp_dis_grp1 |
             (split ? c::ctlr_s_eoimode_s : 0);
    case gic::detail::mode::single:
      break;
    }
    return c::ctlr_s_enable_grp0 | c::ctlr_s_enable_grp1 | c::ctlr_s_ack_ctl | (group0_fiq() ? c::ctlr_s_fiq_en : 0) |
           c::ctlr_s_fiq_byp_dis_grp0 | c::ctlr_s_irq_byp_dis_grp0 | c::ctlr_s_fiq_byp_dis_grp1 |
           c::ctlr_s_irq_byp_dis_grp1 | (split ? (c::ctlr_s_eoimode_s | c::ctlr_s_eoimode_ns) : 0);
  }

  [[nodiscard]] reloco::result<void> init_distributor() noexcept {
    RELOCO_RETURN_IF_ERROR(dist_.write32(gic::gicd::ctlr, 0));
    RELOCO_ASSIGN_OR_RETURN(std::uint8_t mask, current_cpu_mask());
    const std::uint32_t mask4 = 0x01010101u * mask;
    for (std::uint32_t word = 1; word < info_.lines / 32; ++word) {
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
  gicv2_info info_{};
  gic::detail::mode mode_ = gic::detail::mode::single;
  bool initialized_ = false;
  deferral defer_ = deferral::none;
  reloco::array<std::uint8_t, max_cpus> cpu_masks_{};
  gic::detail::line_table table_;
};

} // namespace structo::arch::arm

/** @brief `irqc_ref` support for `gicv2`: see `gic::detail::irqc_glue`. */
template <typename Sync>
struct structo::hw::irqc_traits<structo::arch::arm::gicv2<Sync>>
    : structo::arch::arm::gic::detail::irqc_glue<structo::arch::arm::gicv2<Sync>> {};
