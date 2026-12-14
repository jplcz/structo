// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3.hpp
 * @brief `structo::arch::arm::gicv3<CpuInterface>`: a driver for the Arm GICv3 (and GICv4, without its virtual
 * LPIs) interrupt controller with affinity routing, adapted to `structo::hw::irqc_ref`. The distributor and the
 * redistributors are memory-mapped; the CPU interface is the `ICC_*` system registers, reached through the
 * `CpuInterface` policy: `arm64::gicv3_cpu_interface` on AArch64, `arm::gicv3_cpu_interface` on AArch32, a model in
 * host tests.
 *
 * It runs in the Secure world (TrustZone firmware at EL3, a TEE at Secure EL1) or the Non-secure world (the REE),
 * and on GICs with one Security state (`GICD_CTLR.DS`); see `gic_common.hpp` for what each may do. In the Secure
 * world, the driver's own group is Group 0 at EL3 and Secure Group 1 at Secure EL1.
 *
 * @code
 * // QEMU virt with gic-version=3: GICD at 0x0800'0000, the redistributors at 0x080A'0000.
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x0800'0000), 0x100'0000);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static structo::arch::arm::gicv3<structo::arch::arm64::gicv3_cpu_interface, 288> gic(regs, 0x0, 0xA'0000);
 *
 * structo::arch::arm::gic::config cfg;
 * cfg.security = structo::arch::arm::gic::world::non_secure;
 * (void)gic.try_init(cfg);                 // boot CPU: distributor, its redistributor, its CPU interface
 *
 * structo::hw::irqc_ref pic(gic);
 * auto timer = pic.map_intr(structo::hw::irq_map_data::from_gsi(27));  // virtual timer PPI
 * (void)pic.setup_intr(*timer, {structo::hw::irq_trigger::level, structo::hw::irq_polarity::active_high}, on_tick);
 *
 * // From the IRQ (and FIQ) exception vector:
 * (void)gic.dispatch();
 * @endcode
 *
 * ## The `CpuInterface` policy
 *
 * Held by value (`cpu_interface()` reaches it). The members, all `noexcept`:
 *
 * @code
 * struct my_cpu_interface {
 *   structo::arch::arm::gic::exception_level exception_level() const; // where the driver runs
 *   std::uint64_t mpidr() const;                        // this CPU's MPIDR (Aff3 in [39:32], Aff2..0 in [23:0])
 *   std::uint64_t read_sre(structo::arch::arm::gic::exception_level) const;  // ICC_SRE_EL1/EL2/EL3
 *   void write_sre(structo::arch::arm::gic::exception_level, std::uint64_t);
 *   void write_pmr(std::uint32_t);                      // ICC_PMR_EL1
 *   std::uint64_t read_ctlr() const;   void write_ctlr(std::uint64_t);      // ICC_CTLR_EL1
 *   std::uint64_t read_ctlr_el3() const;   void write_ctlr_el3(std::uint64_t); // ICC_CTLR_EL3
 *   void write_igrpen0(std::uint32_t);   void write_igrpen1(std::uint32_t);   // ICC_IGRPEN0/1_EL1
 *   std::uint64_t read_igrpen1_el3() const;   void write_igrpen1_el3(std::uint64_t);
 *   std::uint32_t read_iar0();   std::uint32_t read_iar1();  // INTID, with a compiler barrier after the read
 *   void write_eoir0(std::uint32_t);   void write_eoir1(std::uint32_t);
 *   void write_sgi0r(std::uint64_t);   void write_sgi1r(std::uint64_t);   void write_asgi1r(std::uint64_t);
 * };
 * @endcode
 *
 * ## Redistributors and CPUs
 *
 * Each CPU's redistributor is found by walking the frames from `gicr_base` (one contiguous region, stride from
 * `GICR_TYPER.VLPIS`) until the one whose affinity matches the CPU's `MPIDR`. Secondary CPUs call
 * `try_init_cpu(index)` after the boot CPU's `try_init`; `index` (below `MaxCpus`) is the logical number
 * `assign_cpu`/`send_ipi` use. SGIs and PPIs (INTIDs 0..31) live in each CPU's redistributor: enabling, disabling or
 * configuring one acts on the calling CPU's.
 *
 * Interrupts are ended with `EOImode` 0 (the `EOIR` write drops the priority and deactivates), after the handler.
 *
 * Not covered: LPIs and the ITS, the extended SPI/PPI ranges, several redistributor regions, the virtual CPU
 * interface, and the GICv3 legacy (memory-mapped) CPU interface: a CPU interface without system-register access
 * fails `try_init` with `error::unsupported_operation`.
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

/** @brief What `gicv3::acknowledge` read: the INTID and which group's register it came from. */
struct RELOCO_COPYABLE gicv3_ack {
  std::uint32_t intid = gic::spurious;
  bool group0 = false; ///< From `ICC_IAR0`: ended through `ICC_EOIR0`.

  [[nodiscard]] constexpr bool is_spurious() const noexcept { return gic::is_special_intid(intid); }
};

/**
 * @brief GICv3 driver. @tparam CpuInterface the `ICC_*` system-register policy (see the @file docs).
 * @tparam MaxIntids INTIDs with an `irq_source` (32..1020). @tparam MaxCpus logical CPUs (`try_init_cpu`).
 * @tparam Sync barrier policy (`gic::native_sync`). Neither copyable nor movable.
 */
template <typename CpuInterface, std::size_t MaxIntids = gic::max_intids, std::size_t MaxCpus = 8,
          typename Sync = gic::native_sync>
class RELOCO_OWNER gicv3 {
  static_assert(MaxCpus >= 1, "at least one CPU");

public:
  /** @brief How many register polls (`RWP`, `ChildrenAsleep`) before giving up with `error::timed_out`. */
  static constexpr std::uint32_t poll_limit = 1'000'000;

  /** @param regs The register space. @param gicd_base, gicr_base Offsets of the distributor and of the first
   * redistributor in it. @param cpu The CPU interface policy. Touches no register; `try_init` does. */
  gicv3(io_space_ref<device_io_space> regs, std::uint64_t gicd_base, std::uint64_t gicr_base,
        CpuInterface cpu = CpuInterface()) noexcept
      : regs_(regs), dist_(regs, gicd_base), gicr_base_(gicr_base), cpu_(cpu) {}

  gicv3(const gicv3 &) = delete;
  gicv3 &operator=(const gicv3 &) = delete;
  gicv3(gicv3 &&) = delete;
  gicv3 &operator=(gicv3 &&) = delete;

  /**
   * @brief Boot CPU: reads the distributor's size and Security support, initializes it (if
   * `cfg.init_distributor`), then this CPU's redistributor and CPU interface as logical CPU @p cpu. Fails with
   * `error::not_found` if the distributor is not a GICv3/v4 or no redistributor matches this CPU,
   * `error::unsupported_operation` without system-register access, `error::timed_out` if the GIC never settles.
   */
  [[nodiscard]] reloco::result<void> try_init(const gic::config &cfg, std::size_t cpu = 0) noexcept {
    cfg_ = cfg;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pidr2, dist_.read32(gic::gicd::pidr2_v3));
    const std::uint32_t rev = gic::gicd::arch_rev(pidr2);
    if (rev != 3 && rev != 4)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t typer, dist_.read32(gic::gicd::typer));
    lines_ = gic::gicd::lines_from_typer(typer);
    mode_ = gic::detail::mode_of(cfg.security, (typer & gic::gicd::typer_security_extn) != 0);
    el_ = cpu_.exception_level();
    initialized_ = true;
    if (cfg.init_distributor)
      RELOCO_RETURN_IF_ERROR(init_distributor());
    return try_init_cpu(cpu);
  }

  /** @brief Secondary CPU (after `try_init` on the boot CPU): finds and wakes this CPU's redistributor, sets up its
   * SGIs and PPIs and its CPU interface, as logical CPU @p cpu. */
  [[nodiscard]] reloco::result<void> try_init_cpu(std::size_t cpu) noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (cpu >= MaxCpus)
      return reloco::unexpected(reloco::error::out_of_range);
    const std::uint64_t mpidr = gic::gicd::affinity_of_mpidr(cpu_.mpidr());
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t rd, find_redistributor(mpidr));
    cpus_[cpu] = cpu_slot{mpidr, rd, true};
    RELOCO_RETURN_IF_ERROR(wake(rd));
    const gic::detail::intid_regs sgi(regs_, rd + gic::gicr::sgi_frame);
    RELOCO_RETURN_IF_ERROR(sgi.reset_word(0, true, mode_ != gic::detail::mode::non_secure, cfg_.non_secure_priority));
    RELOCO_RETURN_IF_ERROR(wait_rwp_redistributor(rd));
    return init_cpu_interface();
  }

  /** @brief Turns this CPU's interface off (its groups disabled), before powering it down. */
  [[nodiscard]] reloco::result<void> try_disable_cpu() noexcept {
    switch (own_mode()) {
    case own::el3_secure:
      cpu_.write_igrpen0(0);
      cpu_.write_igrpen1_el3(cpu_.read_igrpen1_el3() & ~gic::icc::igrpen1_el3_enable_grp1s);
      break;
    case own::single:
      cpu_.write_igrpen0(0);
      cpu_.write_igrpen1(0);
      break;
    case own::el1_secure:
    case own::non_secure:
      cpu_.write_igrpen1(0);
      break;
    }
    Sync::isb();
    return {};
  }

  // ------------------------------------------------------------------
  // What the GIC is
  // ------------------------------------------------------------------

  [[nodiscard]] std::uint32_t lines() const noexcept { return lines_; }
  [[nodiscard]] bool two_security_states() const noexcept { return mode_ != gic::detail::mode::single; }
  [[nodiscard]] gic::exception_level exception_level() const noexcept { return el_; }
  [[nodiscard]] const gic::config &settings() const & noexcept RELOCO_LIFETIMEBOUND { return cfg_; }
  [[nodiscard]] const gic::config &settings() const && = delete;
  [[nodiscard]] CpuInterface &cpu_interface() & noexcept RELOCO_LIFETIMEBOUND { return cpu_; }
  [[nodiscard]] CpuInterface &cpu_interface() && = delete;

  // ------------------------------------------------------------------
  // Per INTID (SGIs and PPIs: the calling CPU's redistributor)
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t intid, bool enabled) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    RELOCO_RETURN_IF_ERROR(f.regs.set_enabled(intid, enabled));
    if (enabled)
      return {};
    return f.redistributor ? wait_rwp_redistributor(f.rd) : wait_rwp_distributor();
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t intid) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.enabled(intid);
  }
  /** @brief Makes @p intid pending (or not) by software. SGIs are sent with `send_sgi`. */
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t intid, bool pending) noexcept {
    if (intid < gic::sgi_count)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.set_pending(intid, pending);
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t intid) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.pending(intid);
  }
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t intid, std::uint8_t priority) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.set_priority(intid, priority);
  }
  [[nodiscard]] reloco::result<std::uint8_t> priority(std::uint32_t intid) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.priority(intid);
  }
  /** @brief Level (high) or edge (rising); `conform` leaves it. Active-low fails with `error::invalid_argument`. */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t intid, hw::irq_config cfg) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    RELOCO_ASSIGN_OR_RETURN(const gic::detail::trigger_request t, gic::detail::trigger_from_config(cfg));
    if (t == gic::detail::trigger_request::leave)
      return {};
    return f.regs.set_edge(intid, t == gic::detail::trigger_request::edge);
  }

  /**
   * @brief Puts @p intid in a group. Secure world (two Security states): any of `gic::group0`,
   * `gic::group1_non_secure`, `gic::group1_secure`. One Security state: `group0` or `group1_non_secure` (Group 1).
   * Non-secure world: only `group1_non_secure`, anything else fails with `error::permission_denied`.
   */
  [[nodiscard]] reloco::result<void> set_group(std::uint32_t intid, hw::irq_security_domain domain) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    if (domain != gic::group0 && domain != gic::group1_non_secure && domain != gic::group1_secure)
      return reloco::unexpected(reloco::error::invalid_argument);
    switch (mode_) {
    case gic::detail::mode::non_secure:
      return domain == gic::group1_non_secure ? reloco::result<void>{}
                                              : reloco::unexpected(reloco::error::permission_denied);
    case gic::detail::mode::single:
      if (domain == gic::group1_secure)
        return reloco::unexpected(reloco::error::invalid_argument);
      return f.regs.set_group(intid, domain != gic::group0, false, false);
    case gic::detail::mode::secure:
      break;
    }
    return f.regs.set_group(intid, domain != gic::group0, domain == gic::group1_secure, true);
  }
  /** @brief The group of @p intid. In the Non-secure world every visible interrupt reads as Non-secure Group 1. */
  [[nodiscard]] reloco::result<hw::irq_security_domain> group(std::uint32_t intid) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    if (mode_ == gic::detail::mode::non_secure)
      return gic::group1_non_secure;
    return f.regs.group(intid, mode_ == gic::detail::mode::secure);
  }

  /** @brief Routes SPI @p intid to logical CPU @p cpu (one that ran `try_init`/`try_init_cpu`). */
  [[nodiscard]] reloco::result<void> set_target(std::uint32_t intid, std::size_t cpu) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (intid < gic::spi_base)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (cpu >= MaxCpus || !cpus_[cpu].valid)
      return reloco::unexpected(reloco::error::not_found);
    return dist_.write64(gic::gicd::irouter_of(intid), cpus_[cpu].mpidr);
  }
  /** @brief Routes SPI @p intid to the calling CPU. */
  [[nodiscard]] reloco::result<void> route_to_current(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (intid < gic::spi_base)
      return reloco::unexpected(reloco::error::invalid_argument);
    return dist_.write64(gic::gicd::irouter_of(intid), gic::gicd::affinity_of_mpidr(cpu_.mpidr()));
  }

  /** @brief The group the driver gives a source it sets up: Group 0 at EL3, Secure Group 1 at Secure EL1/EL2,
   * (Non-secure) Group 1 in the Non-secure world and with one Security state. */
  [[nodiscard]] hw::irq_security_domain own_group() const noexcept {
    switch (own_mode()) {
    case own::el3_secure:
      return gic::group0;
    case own::el1_secure:
      return gic::group1_secure;
    case own::non_secure:
    case own::single:
      break;
    }
    return gic::group1_non_secure;
  }
  /** @brief The configured priority for interrupts of @p domain: `secure_priority` for the Secure groups (in the
   * Secure world), `non_secure_priority` otherwise. */
  [[nodiscard]] std::uint8_t default_priority(hw::irq_security_domain domain) const noexcept {
    return (mode_ == gic::detail::mode::secure && domain != gic::group1_non_secure) ? cfg_.secure_priority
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
   * @brief Sends SGI @p sgi (0..15) of group @p domain to the logical CPUs in @p targets (bitmask words; CPUs that
   * never ran `try_init`/`try_init_cpu` are skipped), one `ICC_SGI*R` write per cluster: `ICC_SGI0R` for Group 0,
   * `ICC_SGI1R` for Group 1 of the sender's Security state, `ICC_ASGI1R` for the other state's (from the Secure
   * world, `group1_non_secure`). The Non-secure world may send `group1_non_secure` only.
   */
  [[nodiscard]] reloco::result<void> send_sgi(std::uint32_t sgi, reloco::span<const std::uint64_t> targets,
                                              hw::irq_security_domain domain) noexcept {
    if (sgi >= gic::sgi_count)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_ASSIGN_OR_RETURN(const sgi_register reg, sgi_register_of(domain));
    reloco::array<bool, MaxCpus> sent{};
    Sync::before_sgi();
    for (std::size_t first = 0; first < MaxCpus; ++first) {
      if (sent[first] || !cpus_[first].valid || !gic::detail::mask_has(targets, first))
        continue;
      const std::uint64_t cluster = cpus_[first].mpidr & ~std::uint64_t{0xFF};
      const std::uint32_t rs = static_cast<std::uint32_t>(cpus_[first].mpidr & 0xFF) / 16;
      std::uint16_t list = 0;
      for (std::size_t c = first; c < MaxCpus; ++c) {
        if (sent[c] || !cpus_[c].valid || !gic::detail::mask_has(targets, c))
          continue;
        const std::uint32_t aff0 = static_cast<std::uint32_t>(cpus_[c].mpidr & 0xFF);
        if ((cpus_[c].mpidr & ~std::uint64_t{0xFF}) != cluster || aff0 / 16 != rs)
          continue;
        list = static_cast<std::uint16_t>(list | (1u << (aff0 % 16)));
        sent[c] = true;
      }
      write_sgi(reg, gic::icc::sgir_value(cluster, rs, list, sgi));
    }
    Sync::isb();
    return {};
  }
  /** @brief Sends SGI @p sgi of the driver's own group to the calling CPU only. */
  [[nodiscard]] reloco::result<void> send_sgi_to_self(std::uint32_t sgi) noexcept {
    if (sgi >= gic::sgi_count)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_ASSIGN_OR_RETURN(const sgi_register reg, sgi_register_of(own_group()));
    const std::uint64_t mpidr = gic::gicd::affinity_of_mpidr(cpu_.mpidr());
    const std::uint32_t aff0 = static_cast<std::uint32_t>(mpidr & 0xFF);
    Sync::before_sgi();
    write_sgi(reg, gic::icc::sgir_value(mpidr, aff0 / 16, static_cast<std::uint16_t>(1u << (aff0 % 16)), sgi));
    Sync::isb();
    return {};
  }

  // ------------------------------------------------------------------
  // Handling interrupts
  // ------------------------------------------------------------------

  /**
   * @brief Acknowledges the highest-priority pending interrupt of the driver's groups: `ICC_IAR1` for Group 1 of
   * this Security state (Secure EL1, the Non-secure world, one Security state), `ICC_IAR0` for Group 0 (EL3, one
   * Security state).
   */
  [[nodiscard]] gicv3_ack acknowledge() noexcept {
    const own o = own_mode();
    if (o != own::el3_secure) {
      const std::uint32_t intid = cpu_.read_iar1();
      if (!gic::is_special_intid(intid) || (o != own::single))
        return gicv3_ack{intid, false};
    }
    return gicv3_ack{cpu_.read_iar0(), true};
  }
  /** @brief Ends an interrupt `acknowledge` returned (a no-op for a spurious one). */
  void end_of_interrupt(gicv3_ack ack) noexcept {
    if (ack.is_spurious())
      return;
    if (ack.group0)
      cpu_.write_eoir0(ack.intid);
    else
      cpu_.write_eoir1(ack.intid);
  }

  /** @brief Acknowledges, handles and ends interrupts until none is pending (at most @p limit); call from the IRQ
   * and FIQ vectors. */
  gic::dispatch_result dispatch(std::uint32_t limit = 64) noexcept {
    gic::dispatch_result out;
    for (std::uint32_t i = 0; i < limit; ++i) {
      const gicv3_ack ack = acknowledge();
      if (ack.is_spurious())
        break;
      if (lines_table_.dispatch(ack.intid))
        ++out.handled;
      else
        ++out.unhandled;
      end_of_interrupt(ack);
    }
    return out;
  }

  // ------------------------------------------------------------------
  // For irqc_ref
  // ------------------------------------------------------------------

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
  struct cpu_slot {
    std::uint64_t mpidr = 0; ///< Affinity fields only.
    std::uint64_t rd = 0;    ///< Offset of the redistributor's `RD_base`.
    bool valid = false;
  };
  struct frame {
    gic::detail::intid_regs regs;
    std::uint64_t rd = 0;
    bool redistributor = false;
  };
  /** Which groups this driver owns on this CPU. */
  enum class own : std::uint8_t { el3_secure, el1_secure, non_secure, single };
  enum class sgi_register : std::uint8_t { sgi0r, sgi1r, asgi1r };

  [[nodiscard]] own own_mode() const noexcept {
    switch (mode_) {
    case gic::detail::mode::secure:
      return el_ == gic::exception_level::el3 ? own::el3_secure : own::el1_secure;
    case gic::detail::mode::non_secure:
      return own::non_secure;
    case gic::detail::mode::single:
      break;
    }
    return own::single;
  }

  [[nodiscard]] reloco::result<void> check(std::uint32_t intid) const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (intid >= lines_)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }

  /** The frame holding @p intid's registers: the distributor for SPIs, the calling CPU's `SGI_base` otherwise. */
  [[nodiscard]] reloco::result<frame> frame_of(std::uint32_t intid) const noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (intid >= gic::spi_base)
      return frame{dist_, 0, false};
    const std::uint64_t mpidr = gic::gicd::affinity_of_mpidr(cpu_.mpidr());
    for (const cpu_slot &slot : cpus_)
      if (slot.valid && slot.mpidr == mpidr)
        return frame{gic::detail::intid_regs(regs_, slot.rd + gic::gicr::sgi_frame), slot.rd, true};
    return reloco::unexpected(reloco::error::invalid_argument); // This CPU never ran try_init/try_init_cpu.
  }

  [[nodiscard]] reloco::result<sgi_register> sgi_register_of(hw::irq_security_domain domain) const noexcept {
    switch (mode_) {
    case gic::detail::mode::non_secure:
      if (domain == gic::group1_non_secure)
        return sgi_register::sgi1r;
      return reloco::unexpected(reloco::error::permission_denied);
    case gic::detail::mode::single:
      if (domain == gic::group0)
        return sgi_register::sgi0r;
      if (domain == gic::group1_non_secure)
        return sgi_register::sgi1r;
      return reloco::unexpected(reloco::error::invalid_argument);
    case gic::detail::mode::secure:
      break;
    }
    if (domain == gic::group0)
      return sgi_register::sgi0r;
    if (domain == gic::group1_secure)
      return sgi_register::sgi1r;
    if (domain == gic::group1_non_secure)
      return sgi_register::asgi1r;
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  void write_sgi(sgi_register reg, std::uint64_t value) noexcept {
    switch (reg) {
    case sgi_register::sgi0r:
      cpu_.write_sgi0r(value);
      return;
    case sgi_register::sgi1r:
      cpu_.write_sgi1r(value);
      return;
    case sgi_register::asgi1r:
      cpu_.write_asgi1r(value);
      return;
    }
  }

  [[nodiscard]] reloco::result<void> wait_rwp_distributor() const noexcept {
    for (std::uint32_t i = 0; i < poll_limit; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, dist_.read32(gic::gicd::ctlr));
      if ((ctlr & gic::gicd::ctlr_rwp) == 0)
        return {};
    }
    return reloco::unexpected(reloco::error::timed_out);
  }
  [[nodiscard]] reloco::result<void> wait_rwp_redistributor(std::uint64_t rd) const noexcept {
    const gic::detail::intid_regs r(regs_, rd);
    for (std::uint32_t i = 0; i < poll_limit; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, r.read32(gic::gicr::ctlr));
      if ((ctlr & gic::gicr::ctlr_rwp) == 0)
        return {};
    }
    return reloco::unexpected(reloco::error::timed_out);
  }

  [[nodiscard]] reloco::result<void> write_dist_ctlr(std::uint32_t value) noexcept {
    RELOCO_RETURN_IF_ERROR(dist_.write32(gic::gicd::ctlr, value));
    return wait_rwp_distributor();
  }

  [[nodiscard]] reloco::result<void> init_distributor() noexcept {
    namespace d = gic::gicd;
    std::uint32_t are = 0;
    std::uint32_t enable = 0;
    switch (mode_) {
    case gic::detail::mode::secure:
      are = d::ctlr_s_are_s | d::ctlr_s_are_ns;
      // Non-secure Group 1 is enabled by the Non-secure world itself (its view's EnableGrp1A).
      enable = d::ctlr_s_enable_grp0 | d::ctlr_s_enable_grp1s;
      break;
    case gic::detail::mode::non_secure:
      are = d::ctlr_ns_are_ns;
      enable = d::ctlr_ns_enable_grp1a;
      break;
    case gic::detail::mode::single:
      are = d::ctlr_ds_are;
      enable = d::ctlr_ds_enable_grp0 | d::ctlr_ds_enable_grp1;
      break;
    }
    // Enables off before the routing mode changes; keep any ARE bit already set (it may be RAO/WI).
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, dist_.read32(d::ctlr));
    RELOCO_RETURN_IF_ERROR(write_dist_ctlr(old & are));
    RELOCO_RETURN_IF_ERROR(write_dist_ctlr(are));

    const std::uint64_t self = gic::gicd::affinity_of_mpidr(cpu_.mpidr());
    for (std::uint32_t word = 1; word < lines_ / 32; ++word) {
      RELOCO_RETURN_IF_ERROR(
          dist_.reset_word(word, true, mode_ != gic::detail::mode::non_secure, cfg_.non_secure_priority));
      for (std::uint32_t i = 0; i < 32; ++i)
        RELOCO_RETURN_IF_ERROR(dist_.write64(d::irouter_of(word * 32 + i), self));
    }
    RELOCO_RETURN_IF_ERROR(wait_rwp_distributor());
    return write_dist_ctlr(are | enable);
  }

  /** Walks the redistributor frames for the one whose `GICR_TYPER` affinity is @p mpidr. */
  [[nodiscard]] reloco::result<std::uint64_t> find_redistributor(std::uint64_t mpidr) const noexcept {
    std::uint64_t rd = gicr_base_;
    for (std::uint32_t n = 0; n < 4096; ++n) {
      const gic::detail::intid_regs r(regs_, rd);
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pidr2, r.read32(gic::gicr::pidr2));
      const std::uint32_t rev = gic::gicd::arch_rev(pidr2);
      if (rev != 3 && rev != 4)
        return reloco::unexpected(reloco::error::not_found);
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t typer, r.read64(gic::gicr::typer));
      if (gic::gicr::mpidr_affinity_of_typer(typer) == mpidr)
        return rd;
      if ((typer & gic::gicr::typer_last) != 0)
        break;
      rd += (typer & gic::gicr::typer_vlpis) != 0 ? gic::gicr::stride_v4 : gic::gicr::stride_v3;
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /** Clears `GICR_WAKER.ProcessorSleep` and waits for `ChildrenAsleep` to clear. In the Non-secure world of a GIC
   * with two Security states the register is Secure only (reads as zero, writes ignored): firmware wakes it. */
  [[nodiscard]] reloco::result<void> wake(std::uint64_t rd) const noexcept {
    const gic::detail::intid_regs r(regs_, rd);
    RELOCO_RETURN_IF_ERROR(r.modify32(gic::gicr::waker, gic::gicr::waker_processor_sleep, 0));
    for (std::uint32_t i = 0; i < poll_limit; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t waker, r.read32(gic::gicr::waker));
      if ((waker & gic::gicr::waker_children_asleep) == 0)
        return {};
    }
    return reloco::unexpected(reloco::error::timed_out);
  }

  /** System-register access at every level from this one down, priority mask open, EOImode 0, own groups on. */
  [[nodiscard]] reloco::result<void> init_cpu_interface() noexcept {
    namespace i = gic::icc;
    using el = gic::exception_level;
    if (el_ == el::el3) {
      cpu_.write_sre(el::el3, cpu_.read_sre(el::el3) | i::sre_sre | i::sre_dfb | i::sre_dib | i::sre_enable);
      Sync::isb();
    }
    if (el_ != el::el1) {
      if (el_ == el::el2) {
        cpu_.write_sre(el::el2, cpu_.read_sre(el::el2) | i::sre_sre | i::sre_enable);
        Sync::isb();
      }
    }
    cpu_.write_sre(el::el1, cpu_.read_sre(el::el1) | i::sre_sre);
    Sync::isb();
    if ((cpu_.read_sre(el_) & i::sre_sre) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);

    cpu_.write_pmr(0xFF);
    if (el_ == el::el3)
      cpu_.write_ctlr_el3(cpu_.read_ctlr_el3() &
                          ~(i::ctlr_el3_eoimode_el3 | i::ctlr_el3_eoimode_el1s | i::ctlr_el3_eoimode_el1ns));
    else
      cpu_.write_ctlr(cpu_.read_ctlr() & ~i::ctlr_eoimode);

    switch (own_mode()) {
    case own::el3_secure:
      cpu_.write_igrpen0(1);
      cpu_.write_igrpen1_el3(cpu_.read_igrpen1_el3() | i::igrpen1_el3_enable_grp1s);
      break;
    case own::single:
      cpu_.write_igrpen0(1);
      cpu_.write_igrpen1(1);
      break;
    case own::el1_secure:
    case own::non_secure:
      cpu_.write_igrpen1(1);
      break;
    }
    Sync::isb();
    return {};
  }

  io_space_ref<device_io_space> regs_;
  gic::detail::intid_regs dist_;
  std::uint64_t gicr_base_;
  CpuInterface cpu_;
  gic::config cfg_{};
  gic::detail::mode mode_ = gic::detail::mode::single;
  gic::exception_level el_ = gic::exception_level::el1;
  std::uint32_t lines_ = 0;
  bool initialized_ = false;
  reloco::array<cpu_slot, MaxCpus> cpus_{};
  gic::detail::line_table<MaxIntids> lines_table_;
};

} // namespace structo::arch::arm

/** @brief `irqc_ref` support for `gicv3`: see `gic::detail::irqc_glue`. */
template <typename CpuInterface, std::size_t MaxIntids, std::size_t MaxCpus, typename Sync>
struct structo::hw::irqc_traits<structo::arch::arm::gicv3<CpuInterface, MaxIntids, MaxCpus, Sync>>
    : structo::arch::arm::gic::detail::irqc_glue<structo::arch::arm::gicv3<CpuInterface, MaxIntids, MaxCpus, Sync>> {};
