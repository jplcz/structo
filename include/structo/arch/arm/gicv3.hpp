// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3.hpp
 * @brief `structo::arch::arm::gicv3<CpuInterface>`: a driver for the Arm GICv3 and GICv4 interrupt controller with
 * affinity routing, adapted to `structo::hw::irqc_ref`. It covers SGIs, PPIs and SPIs, the GICv3.1 extended PPI and
 * SPI ranges, and physical LPIs (with an ITS: `gicv3_its.hpp`). The distributor and the redistributors are
 * memory-mapped; the CPU interface is the `ICC_*` system registers, reached through the `CpuInterface` policy:
 * `arm64::gicv3_cpu_interface` on AArch64, `arm::gicv3_cpu_interface` on AArch32, a model in host tests.
 *
 * It runs in the Secure world (TrustZone firmware at EL3, a TEE at Secure EL1) or the Non-secure world (the REE, or a
 * hypervisor at EL2), and on GICs with one Security state (`GICD_CTLR.DS`); see `gic_common.hpp` for what each may
 * do. In the Secure world, the driver's own group is Group 0 at EL3 and Secure Group 1 at Secure EL1. A guest of a
 * hypervisor drives its virtual CPU interface with the same class (the `ICC_*` registers then reach `ICV_*`), with
 * `config::init_distributor` and `config::init_private` false; the hypervisor's side is `gicv3_hyp.hpp`.
 *
 * @code
 * namespace arm = structo::arch::arm;
 * // QEMU virt with gic-version=3: GICD at 0x0800'0000, the redistributors at 0x080A'0000.
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x0800'0000), 0x100'0000);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static arm::gicv3<structo::arch::arm64::gicv3_cpu_interface> gic(regs, 0x0, 0xA'0000);
 *
 * auto info = gic.probe();                             // what the GIC implements
 * static arm::gic::line lines[1020 + 64 + 1024];        // or allocate info->line_slots() entries
 * static arm::gicv3_cpu cpus[8];                        // or info->redistributors entries
 *
 * arm::gic::config cfg;
 * cfg.security = arm::gic::world::non_secure;
 * (void)gic.try_init(cfg, {reloco::span<arm::gic::line>(lines, info->line_slots()),
 *                          reloco::span<arm::gicv3_cpu>(cpus, info->redistributors)});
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
 *   void write_eoir0(std::uint32_t);   void write_eoir1(std::uint32_t);   void write_dir(std::uint32_t);
 *   void write_sgi0r(std::uint64_t);   void write_sgi1r(std::uint64_t);   void write_asgi1r(std::uint64_t);
 * };
 * @endcode
 *
 * ## Redistributors and CPUs
 *
 * The redistributors are found in one or more regions (the devicetree's `#redistributor-regions`), each walked from
 * its base frame by frame (stride from `GICR_TYPER.VLPIS`, or the region's `stride`) until a frame with
 * `GICR_TYPER.Last` or the end of the region. Each CPU's is the one whose affinity matches its `MPIDR`. Secondary
 * CPUs call `try_init_cpu(index)` after the boot CPU's `try_init`; `index` (below the size of the `gicv3_cpu` array)
 * is the logical number `assign_cpu`/`send_ipi` use. SGIs, PPIs and extended PPIs live in each CPU's redistributor:
 * enabling, disabling or configuring one acts on the calling CPU's.
 *
 * ## LPIs
 *
 * `try_init_lpis` (boot CPU) and `try_init_cpu_lpis` (each other CPU) set LPIs up: one configuration table for the
 * GIC (one byte per LPI: priority and enable) and one pending table per redistributor, both caller memory
 * (`gic::dma_buffer`, sizes from `property_table_bytes`/`pending_table_bytes`). LPIs are Non-secure Group 1, edge
 * triggered, without an active state, and are routed by the ITS that raises them. Changing one's enable or priority
 * rewrites its byte and has the GIC reread it: through `GICR_INVLPIR` when the redistributors have
 * `GICR_TYPER.DirectLPI`, otherwise through the invalidator the ITS driver links (`link_lpi_invalidator`).
 * As `irqc_ref` sources, LPIs are MSIs: `irq_map_data::from_msi(n)` is LPI `8192 + n`.
 *
 * ## Ending interrupts
 *
 * See `gic_common.hpp`. A handler running under `dispatch()` may call `defer_to_thread()`: EOImode 0 masks the
 * interrupt before ending it, EOImode 1 (`split_eoi`) only drops its priority and leaves it active; either way it
 * does not fire again until `complete_deferred(intid)` (or `irqc_ref::post_ithread`). LPIs are only ended (a new
 * message while the thread runs is handled after it). `defer_deactivation()` (EOImode 1) leaves the interrupt active
 * for someone else to deactivate, e.g. a guest through a hardware list register.
 *
 * ## Suspend, resume and CPU hotplug
 *
 * See `gic_common.hpp`. A CPU going offline: `save_cpu`, `try_disable_cpu`, `try_sleep_cpu` (Secure world or one
 * Security state; otherwise firmware does it). Back online: `restore_cpu` (which also re-enables its LPIs if power
 * was lost). System suspend adds `save_distributor` before and `restore_distributor` after (on the boot CPU, before
 * its `restore_cpu`); an ITS has its own (`gicv3_its::save`/`restore`).
 *
 * Not covered: the GICv3 legacy (memory-mapped) CPU interface, which GIC-500 and later do not implement: a CPU
 * interface without system-register access fails `try_init` with `error::unsupported_operation`. GICv4 direct
 * injection of virtual LPIs is not driven either.
 */

#include "gic_common.hpp"

#include "../../detail/erased_context.hpp"
#include "../../hw/irqc_ref.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/pin_list.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace structo::arch::arm {

namespace gic {

/** @brief A region of contiguous redistributor frames (one entry of the devicetree's `reg` after the distributor). */
struct redistributor_region {
  std::uint64_t base = 0;   ///< Offset of its first `RD_base` frame in the register space.
  std::uint64_t size = 0;   ///< Bytes; 0: up to the frame with `GICR_TYPER.Last`.
  std::uint64_t stride = 0; ///< Bytes between redistributors (`redistributor-stride`); 0: from `GICR_TYPER.VLPIS`.
};

/**
 * @brief How the GIC is made to reread an LPI's configuration when the redistributors cannot: an ITS driver is one.
 * A pinned node the `gicv3` holds through `link_lpi_invalidator` (Rust's `Pin<&dyn Invalidate>`), unlinked from it
 * when it goes, so the GIC never reaches a destroyed invalidator and keeps no borrow of it.
 */
class lpi_invalidator {
public:
  lpi_invalidator(const lpi_invalidator &) = delete;
  lpi_invalidator &operator=(const lpi_invalidator &) = delete;
  lpi_invalidator(lpi_invalidator &&) = delete;
  lpi_invalidator &operator=(lpi_invalidator &&) = delete;

  /** @brief Has the GIC reread every LPI's configuration. */
  [[nodiscard]] virtual reloco::result<void> invalidate_lpis() const noexcept = 0;

  /** @brief Whether a `gicv3` holds this invalidator. */
  [[nodiscard]] bool linked() const noexcept { return hook_.linked(); }
  /** @brief Takes this invalidator off the `gicv3` holding it, if any. */
  void unlink() const noexcept { hook_.unlink(); }

protected:
  lpi_invalidator() noexcept = default;
  ~lpi_invalidator() = default;

private:
  reloco::pin_list_hook hook_{};

public:
  /// The invalidators a `gicv3` holds.
  using list = reloco::pin_list<lpi_invalidator, &lpi_invalidator::hook_>;
};

} // namespace gic

/** @brief What `gicv3::acknowledge` read: the INTID and which group's register it came from. */
struct gicv3_ack {
  std::uint32_t intid = gic::spurious;
  bool group0 = false; ///< From `ICC_IAR0`: ended through `ICC_EOIR0`.

  [[nodiscard]] constexpr bool is_spurious() const noexcept { return gic::is_special_intid(intid); }
};

/** @brief What `gicv3::probe` found. */
struct gicv3_info {
  std::uint32_t lines = 0;          ///< SGIs, PPIs and SPIs: INTIDs 0 .. lines - 1.
  std::uint32_t ext_ppis = 0;       ///< Extended PPIs per redistributor (GICv3.1).
  std::uint32_t ext_spis = 0;       ///< Extended SPIs (GICv3.1).
  std::uint32_t redistributors = 0; ///< Redistributor frames found: the most CPUs `try_init_cpu` can take.
  std::uint32_t id_bits = 0;        ///< INTID bits (LPIs up to 2^id_bits - 1).
  std::uint32_t revision = 0;       ///< Architecture revision: 3 or 4.
  bool two_security_states = false;
  bool lpis = false;       ///< The distributor and every redistributor support physical LPIs.
  bool direct_lpi = false; ///< The redistributors take `GICR_SETLPIR`/`INVLPIR`.

  /** @brief The size of the `gic::line` array that gives every INTID except LPIs a source. */
  [[nodiscard]] constexpr std::uint32_t line_slots() const noexcept { return lines + ext_ppis + ext_spis; }
};

/** @brief One logical CPU's redistributor, filled by `try_init`/`try_init_cpu` in the caller's array. */
struct gicv3_cpu {
  std::uint64_t mpidr = 0;            ///< Affinity fields only.
  std::uint64_t rd = 0;               ///< Offset of the redistributor's `RD_base` frame in the register space.
  std::uint32_t processor_number = 0; ///< `GICR_TYPER.Processor_Number` (an ITS target when `GITS_TYPER.PTA` is 0).
  bool valid = false;
  std::uint64_t pending_table = 0; ///< Bus address of its LPI pending table (`try_init_cpu_lpis`), or 0.
};

/** @brief The storage `gicv3::try_init` binds: `lines` (`probe().line_slots()` entries for every INTID to have a
 * source) and one `gicv3_cpu` per logical CPU that will run `try_init`/`try_init_cpu`. */
struct RELOCO_POINTER gicv3_storage {
  reloco::span<gic::line> lines{};
  reloco::span<gicv3_cpu> cpus{};
};

/** @brief The storage `gicv3::try_init_lpis` binds: one `gic::line` per LPI (INTID 8192 + index) and the LPI
 * configuration table (`property_table_bytes(lpi_id_bits(lines.size()))` bytes, 4 KiB aligned). */
struct RELOCO_POINTER gicv3_lpi_storage {
  reloco::span<gic::line> lines{};
  gic::dma_buffer properties{};
};

/**
 * @brief GICv3 driver. @tparam CpuInterface the `ICC_*` system-register policy (see the @file docs).
 * @tparam Sync barrier policy (`gic::native_sync`). Neither copyable nor movable.
 */
template <typename CpuInterface, typename Sync = gic::native_sync> class RELOCO_OWNER gicv3 {
public:
  /** @brief How many register polls (`RWP`, `ChildrenAsleep`, `SYNCR`) before giving up with `error::timed_out`. */
  static constexpr std::uint32_t poll_limit = 1'000'000;
  /** @brief Alignment of a redistributor's LPI pending table. */
  static constexpr std::uint64_t pending_table_alignment = 0x1'0000;
  /** @brief Alignment of the LPI configuration table. */
  static constexpr std::uint64_t property_table_alignment = 0x1000;

  /** @param regs The register space. @param gicd_base, gicr_base Offsets of the distributor and of the (single
   * region of) redistributors in it. @param cpu The CPU interface policy. Touches no register. */
  gicv3(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t gicd_base, std::uint64_t gicr_base,
        CpuInterface cpu = CpuInterface()) noexcept
      : regs_(regs), dist_(regs, gicd_base), dist_ext_(regs, gicd_base, gic::detail::extended_offsets),
        own_region_{{gic::redistributor_region{gicr_base, 0, 0}}}, regions_(own_region_.data(), own_region_.size()),
        cpu_(cpu) {}
  /** @param regions The redistributor regions (caller storage, outliving the driver). */
  gicv3(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t gicd_base,
        reloco::span<const gic::redistributor_region> regions RELOCO_LIFETIMEBOUND,
        CpuInterface cpu = CpuInterface()) noexcept
      : regs_(regs), dist_(regs, gicd_base), dist_ext_(regs, gicd_base, gic::detail::extended_offsets),
        regions_(regions), cpu_(cpu) {}

  gicv3(const gicv3 &) = delete;
  gicv3 &operator=(const gicv3 &) = delete;
  gicv3(gicv3 &&) = delete;
  gicv3 &operator=(gicv3 &&) = delete;

  /** @brief Reads what the distributor and the redistributors implement. Fails with `error::not_found` if the
   * distributor is not a GICv3/v4 or no redistributor is found. */
  [[nodiscard]] reloco::result<gicv3_info> probe() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pidr2, dist_.read32(gic::gicd::pidr2_v3));
    const std::uint32_t rev = gic::gicd::arch_rev(pidr2);
    if (rev != 3 && rev != 4)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t typer, dist_.read32(gic::gicd::typer));
    gicv3_info info;
    info.revision = rev;
    info.lines = gic::gicd::lines_from_typer(typer);
    info.ext_spis = gic::gicd::ext_spis_from_typer(typer);
    info.id_bits = gic::gicd::id_bits_from_typer(typer);
    info.two_security_states = (typer & gic::gicd::typer_security_extn) != 0;
    info.lpis = (typer & gic::gicd::typer_lpis) != 0;
    bool every_plpis = true;
    RELOCO_RETURN_IF_ERROR(walk([&](std::uint64_t, std::uint64_t rtyper) {
      if (info.redistributors == 0) {
        info.ext_ppis = gic::gicr::ext_ppis_from_typer(rtyper);
        info.direct_lpi = (rtyper & gic::gicr::typer_direct_lpi) != 0;
      }
      every_plpis = every_plpis && (rtyper & gic::gicr::typer_plpis) != 0;
      ++info.redistributors;
      return false;
    }));
    if (info.redistributors == 0)
      return reloco::unexpected(reloco::error::not_found);
    info.lpis = info.lpis && every_plpis;
    return info;
  }

  /**
   * @brief Boot CPU: probes, binds @p storage, initializes the distributor (if `cfg.init_distributor`), then this
   * CPU's redistributor and CPU interface as logical CPU @p cpu. Fails with `error::not_found` if the distributor
   * is not a GICv3/v4 or no redistributor matches this CPU, `error::unsupported_operation` without system-register
   * access, `error::out_of_range` if @p cpu is past `storage.cpus`, `error::timed_out` if the GIC never settles.
   */
  [[nodiscard]] reloco::result<void> try_init(const gic::config &cfg,
                                              gicv3_storage storage RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                              std::size_t cpu = 0) noexcept {
    cfg_ = cfg;
    RELOCO_ASSIGN_OR_RETURN(const gicv3_info info, probe());
    info_ = info;
    mode_ = gic::detail::mode_of(cfg.security, info.two_security_states);
    el_ = cpu_.exception_level();
    cpus_ = storage.cpus;
    for (gicv3_cpu &c : cpus_)
      c = gicv3_cpu{};
    table_.bind(storage.lines, gic::detail::intid_map{info.lines, info.ext_ppis, info.ext_spis});
    initialized_ = true;
    if (cfg.init_distributor)
      RELOCO_RETURN_IF_ERROR(init_distributor());
    return try_init_cpu(cpu);
  }

  /** @brief Secondary CPU (after `try_init` on the boot CPU): finds and wakes this CPU's redistributor, sets up its
   * SGIs and PPIs (if `init_private`) and its CPU interface, as logical CPU @p cpu. */
  [[nodiscard]] reloco::result<void> try_init_cpu(std::size_t cpu) noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (cpu >= cpus_.size())
      return reloco::unexpected(reloco::error::out_of_range);
    const std::uint64_t mpidr = gic::gicd::affinity_of_mpidr(cpu_.mpidr());
    std::uint64_t rd = 0;
    std::uint64_t rtyper = 0;
    bool found = false;
    RELOCO_RETURN_IF_ERROR(walk([&](std::uint64_t at, std::uint64_t t) {
      if (gic::gicr::mpidr_affinity_of_typer(t) != mpidr)
        return false;
      rd = at;
      rtyper = t;
      found = true;
      return true;
    }));
    if (!found)
      return reloco::unexpected(reloco::error::not_found);
    const std::uint64_t pending_table = cpus_[cpu].valid && cpus_[cpu].rd == rd ? cpus_[cpu].pending_table : 0;
    cpus_[cpu] = gicv3_cpu{mpidr, rd, gic::gicr::processor_number_of_typer(rtyper), true, pending_table};
    if (cfg_.init_private) {
      RELOCO_RETURN_IF_ERROR(wake(rd));
      const gic::detail::intid_regs sgi(regs_, rd + gic::gicr::sgi_frame);
      const bool clear_modifier = mode_ != gic::detail::mode::non_secure;
      for (std::uint32_t word = 0; word < 1 + info_.ext_ppis / 32; ++word)
        RELOCO_RETURN_IF_ERROR(sgi.reset_word(word, true, clear_modifier, cfg_.non_secure_priority, word == 0));
      RELOCO_RETURN_IF_ERROR(wait_rwp_redistributor(rd));
    }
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
  // LPIs
  // ------------------------------------------------------------------

  /** @brief The fewest INTID bits covering @p lpis LPIs (at least 14). */
  [[nodiscard]] static constexpr std::uint32_t lpi_id_bits(std::size_t lpis) noexcept {
    std::uint32_t bits = gic::min_lpi_id_bits;
    while (bits < 32 && (std::uint64_t{1} << bits) - gic::lpi_base < lpis)
      ++bits;
    return bits;
  }
  /** @brief Bytes of the LPI configuration table for @p id_bits INTID bits. */
  [[nodiscard]] static constexpr std::uint64_t property_table_bytes(std::uint32_t id_bits) noexcept {
    return (std::uint64_t{1} << id_bits) - gic::lpi_base;
  }
  /** @brief Bytes of one redistributor's LPI pending table for @p id_bits INTID bits (64 KiB aligned). */
  [[nodiscard]] static constexpr std::uint64_t pending_table_bytes(std::uint32_t id_bits) noexcept {
    return (std::uint64_t{1} << id_bits) / 8;
  }

  /**
   * @brief Boot CPU, after `try_init`: binds the LPIs' sources and configuration table (every LPI disabled, at
   * `non_secure_priority`), then enables LPIs on this CPU's redistributor with @p pending as its pending table.
   * Fails with `error::permission_denied` in the Secure world (LPIs are Non-secure), `error::unsupported_operation`
   * without LPIs, `error::out_of_range` for more LPIs than the GIC's INTID bits allow, `error::invalid_argument` for
   * a table too small or misaligned, `error::busy` if the redistributor's LPIs are already enabled (they cannot be
   * reprogrammed until a reset).
   */
  [[nodiscard]] reloco::result<void> try_init_lpis(gicv3_lpi_storage storage RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                                   gic::dma_buffer pending) noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (mode_ == gic::detail::mode::secure)
      return reloco::unexpected(reloco::error::permission_denied);
    if (!info_.lpis)
      return reloco::unexpected(reloco::error::unsupported_operation);
    const std::uint32_t bits = lpi_id_bits(storage.lines.size());
    if (bits > info_.id_bits)
      return reloco::unexpected(reloco::error::out_of_range);
    if (storage.properties.size() < property_table_bytes(bits) ||
        !storage.properties.aligned_to(property_table_alignment))
      return reloco::unexpected(reloco::error::invalid_argument);
    lpi_bits_ = bits;
    props_ = storage.properties.cpu;
    props_bus_ = storage.properties.bus.value;
    const std::uint8_t off = gic::gicr::lpi_property(cfg_.non_secure_priority, false);
    for (std::uint8_t &b : props_)
      b = off;
    table_.bind_lpis(storage.lines);
    lpis_ready_ = true;
    return try_init_cpu_lpis(pending);
  }

  /** @brief Each CPU (after its `try_init_cpu` and the boot CPU's `try_init_lpis`): enables LPIs on its
   * redistributor, with @p pending (`pending_table_bytes(lpi_id_bits())` bytes, 64 KiB aligned, zeroed here) as its
   * pending table. */
  [[nodiscard]] reloco::result<void> try_init_cpu_lpis(gic::dma_buffer pending) noexcept {
    if (!lpis_ready_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (pending.size() < pending_table_bytes(lpi_bits_) || !pending.aligned_to(pending_table_alignment))
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const std::size_t cpu, current_cpu());
    const gic::detail::intid_regs r(regs_, cpus_[cpu].rd);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, r.read32(gic::gicr::ctlr));
    if ((ctlr & gic::gicr::ctlr_enable_lpis) != 0)
      return reloco::unexpected(reloco::error::busy);
    for (std::uint8_t &b : pending.cpu)
      b = 0;
    Sync::clean(pending.cpu.data(), pending.cpu.size());
    return enable_lpis(cpu, pending.bus.value, true);
  }

  /** @brief Has @p inv make LPI configuration changes reach the GIC when the redistributors lack `DirectLPI` (the ITS
   * driver links itself): the GIC holds it until it goes, and the first one linked is used. */
  void link_lpi_invalidator(const gic::lpi_invalidator &inv) const noexcept {
    inv.unlink();
    invalidators_.push_back(inv);
  }
  /** @brief Whether `try_init_lpis` succeeded. */
  [[nodiscard]] bool lpis_enabled() const noexcept { return lpis_ready_; }
  /** @brief The INTID bits the LPI tables cover (after `try_init_lpis`). */
  [[nodiscard]] std::uint32_t lpi_id_bits() const noexcept { return lpi_bits_; }
  /** @brief LPIs with a source: INTIDs 8192 .. 8192 + lpi_count() - 1. */
  [[nodiscard]] std::uint32_t lpi_count() const noexcept { return table_.lpis(); }

  // ------------------------------------------------------------------
  // Suspend, resume and CPU hotplug (see gic_common.hpp)
  // ------------------------------------------------------------------

  /** @brief Words `save_cpu`/`restore_cpu` use: the calling CPU's SGIs, PPIs and extended PPIs (after `try_init`). */
  [[nodiscard]] std::size_t cpu_context_words() const noexcept {
    return (1 + info_.ext_ppis / 32) * gic::detail::word_context::words(true);
  }
  /** @brief Words `save_distributor`/`restore_distributor` use (after `try_init`). */
  [[nodiscard]] std::size_t distributor_context_words() const noexcept {
    const std::size_t per_word = gic::detail::word_context::words(true) + 64; // + 32 IROUTERs
    return 1 + (info_.lines / 32 - 1) * per_word + (info_.ext_spis / 32) * per_word;
  }

  /** @brief System suspend: saves the distributor (SPIs, extended SPIs, their routing, `GICD_CTLR`) into @p words. */
  [[nodiscard]] reloco::result<void> save_distributor(reloco::span<std::uint32_t> words) const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    gic::detail::context_cursor<std::uint32_t> c(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, dist_.read32(gic::gicd::ctlr));
    RELOCO_RETURN_IF_ERROR(c.put(ctlr & ~gic::gicd::ctlr_rwp));
    for (std::uint32_t w = 1; w < info_.lines / 32; ++w)
      RELOCO_RETURN_IF_ERROR(save_spi_word(dist_, gic::detail::classic_offsets, w, w * 32, c));
    for (std::uint32_t w = 0; w < info_.ext_spis / 32; ++w)
      RELOCO_RETURN_IF_ERROR(save_spi_word(dist_ext_, gic::detail::extended_offsets, w, gic::ext_spi_base + w * 32, c));
    return {};
  }
  /** @brief Resume (on the boot CPU, before `restore_cpu`): writes back what `save_distributor` saved, the
   * distributor's groups disabled meanwhile. */
  [[nodiscard]] reloco::result<void> restore_distributor(reloco::span<const std::uint32_t> words) noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    gic::detail::context_cursor<const std::uint32_t> c(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, c.get());
    const std::uint32_t are = ctlr & (gic::gicd::ctlr_s_are_s | gic::gicd::ctlr_s_are_ns | gic::gicd::ctlr_s_ds);
    RELOCO_RETURN_IF_ERROR(write_dist_ctlr(are));
    for (std::uint32_t w = 1; w < info_.lines / 32; ++w)
      RELOCO_RETURN_IF_ERROR(restore_spi_word(dist_, gic::detail::classic_offsets, w, w * 32, c));
    for (std::uint32_t w = 0; w < info_.ext_spis / 32; ++w)
      RELOCO_RETURN_IF_ERROR(
          restore_spi_word(dist_ext_, gic::detail::extended_offsets, w, gic::ext_spi_base + w * 32, c));
    RELOCO_RETURN_IF_ERROR(wait_rwp_distributor());
    return write_dist_ctlr(ctlr);
  }

  /** @brief CPU going offline (or suspend), on that CPU: saves its SGIs, PPIs and extended PPIs into @p words;
   * follow with `try_disable_cpu` and `try_sleep_cpu`. */
  [[nodiscard]] reloco::result<void> save_cpu(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::size_t cpu, current_cpu());
    const gic::detail::intid_regs sgi(regs_, cpus_[cpu].rd + gic::gicr::sgi_frame);
    gic::detail::context_cursor<std::uint32_t> c(words);
    for (std::uint32_t w = 0; w < 1 + info_.ext_ppis / 32; ++w)
      RELOCO_RETURN_IF_ERROR(gic::detail::word_context::save(sgi, gic::detail::classic_offsets, w, true, c));
    return {};
  }
  /**
   * @brief CPU back online (or resume), on that CPU: wakes its redistributor, writes back what `save_cpu` saved,
   * re-initializes its CPU interface from the configuration, and, if its LPIs were enabled and the redistributor
   * lost them (power was removed), enables them again on the same tables, keeping the pending table's contents.
   */
  [[nodiscard]] reloco::result<void> restore_cpu(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::size_t cpu, current_cpu());
    const std::uint64_t rd = cpus_[cpu].rd;
    if (mode_ != gic::detail::mode::non_secure)
      RELOCO_RETURN_IF_ERROR(wake(rd));
    const gic::detail::intid_regs sgi(regs_, rd + gic::gicr::sgi_frame);
    gic::detail::context_cursor<const std::uint32_t> c(words);
    for (std::uint32_t w = 0; w < 1 + info_.ext_ppis / 32; ++w)
      RELOCO_RETURN_IF_ERROR(gic::detail::word_context::restore(sgi, gic::detail::classic_offsets, w, true, w == 0, c));
    RELOCO_RETURN_IF_ERROR(wait_rwp_redistributor(rd));
    RELOCO_RETURN_IF_ERROR(init_cpu_interface());
    if (!lpis_ready_ || cpus_[cpu].pending_table == 0)
      return {};
    const gic::detail::intid_regs r(regs_, rd);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, r.read32(gic::gicr::ctlr));
    if ((ctlr & gic::gicr::ctlr_enable_lpis) != 0)
      return {};
    return enable_lpis(cpu, cpus_[cpu].pending_table, false);
  }
  /**
   * @brief CPU going offline, after `try_disable_cpu`: marks its redistributor asleep (`GICR_WAKER.ProcessorSleep`)
   * and waits until it is quiescent, so power can be removed. In the Non-secure world of a GIC with two Security
   * states the register is Secure: `error::permission_denied` (firmware, e.g. PSCI `CPU_OFF`, does it).
   */
  [[nodiscard]] reloco::result<void> try_sleep_cpu() noexcept {
    if (mode_ == gic::detail::mode::non_secure)
      return reloco::unexpected(reloco::error::permission_denied);
    RELOCO_ASSIGN_OR_RETURN(const std::size_t cpu, current_cpu());
    const std::uint64_t rd = cpus_[cpu].rd;
    const gic::detail::intid_regs r(regs_, rd);
    RELOCO_RETURN_IF_ERROR(r.modify32(gic::gicr::waker, 0, gic::gicr::waker_processor_sleep));
    for (std::uint32_t i = 0; i < poll_limit; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t waker, r.read32(gic::gicr::waker));
      if ((waker & gic::gicr::waker_children_asleep) != 0)
        return {};
    }
    return reloco::unexpected(reloco::error::timed_out);
  }

  // ------------------------------------------------------------------
  // What the GIC is
  // ------------------------------------------------------------------

  [[nodiscard]] const gicv3_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const gicv3_info &info() const && = delete;
  [[nodiscard]] std::uint32_t lines() const noexcept { return info_.lines; }
  [[nodiscard]] bool two_security_states() const noexcept { return mode_ != gic::detail::mode::single; }
  [[nodiscard]] gic::exception_level exception_level() const noexcept { return el_; }
  [[nodiscard]] const gic::config &settings() const & noexcept RELOCO_LIFETIMEBOUND { return cfg_; }
  [[nodiscard]] const gic::config &settings() const && = delete;
  [[nodiscard]] CpuInterface &cpu_interface() & noexcept RELOCO_LIFETIMEBOUND { return cpu_; }
  [[nodiscard]] CpuInterface &cpu_interface() && = delete;
  /** @brief Logical CPUs the driver has room for. */
  [[nodiscard]] std::size_t cpu_count() const noexcept { return cpus_.size(); }
  /** @brief Logical CPU @p cpu's redistributor (`error::not_found` if it never ran `try_init`/`try_init_cpu`). */
  [[nodiscard]] reloco::result<gicv3_cpu> cpu(std::size_t cpu) const noexcept {
    if (cpu >= cpus_.size() || !cpus_[cpu].valid)
      return reloco::unexpected(reloco::error::not_found);
    return cpus_[cpu];
  }
  /** @brief The calling CPU's logical number (`error::not_found` if it never ran `try_init`/`try_init_cpu`). */
  [[nodiscard]] reloco::result<std::size_t> current_cpu() const noexcept {
    const std::uint64_t mpidr = gic::gicd::affinity_of_mpidr(cpu_.mpidr());
    for (std::size_t i = 0; i < cpus_.size(); ++i)
      if (cpus_[i].valid && cpus_[i].mpidr == mpidr)
        return i;
    return reloco::unexpected(reloco::error::not_found);
  }

  // ------------------------------------------------------------------
  // Per INTID (SGIs, PPIs, extended PPIs: the calling CPU's redistributor)
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t intid, bool enabled) noexcept {
    if (gic::is_lpi(intid)) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, lpi_index(intid));
      return write_property(intid, i, gic::gicr::lpi_property(props_[i], enabled));
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    RELOCO_RETURN_IF_ERROR(f.regs.set_enabled(f.index, enabled));
    if (enabled)
      return {};
    return f.redistributor ? wait_rwp_redistributor(f.rd) : wait_rwp_distributor();
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t intid) noexcept {
    if (gic::is_lpi(intid)) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, lpi_index(intid));
      return (props_[i] & gic::gicr::lpi_prop_enable) != 0;
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.enabled(f.index);
  }
  /** @brief Makes @p intid pending (or not) by software. SGIs are sent with `send_sgi`; an LPI needs
   * `GICR_TYPER.DirectLPI` (otherwise `error::unsupported_operation`: use the ITS's `trigger`). */
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t intid, bool pending) noexcept {
    if (intid < gic::sgi_count)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (gic::is_lpi(intid)) {
      RELOCO_RETURN_IF_ERROR(lpi_index(intid));
      if (!info_.direct_lpi)
        return reloco::unexpected(reloco::error::unsupported_operation);
      RELOCO_ASSIGN_OR_RETURN(const std::size_t cpu, current_cpu());
      const gic::detail::intid_regs r(regs_, cpus_[cpu].rd);
      return r.write64(pending ? gic::gicr::setlpir : gic::gicr::clrlpir, intid);
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.set_pending(f.index, pending);
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t intid) noexcept {
    if (gic::is_lpi(intid))
      return reloco::unexpected(reloco::error::unsupported_operation);
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.pending(f.index);
  }
  /** @brief Activates or deactivates @p intid through the distributor or redistributor (`ISACTIVER`/
   * `ICACTIVER`), from any CPU for SPIs. LPIs have no active state (`error::invalid_argument`). */
  [[nodiscard]] reloco::result<void> set_active(std::uint32_t intid, bool active) noexcept {
    if (gic::is_lpi(intid))
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.set_active(f.index, active);
  }
  [[nodiscard]] reloco::result<bool> active(std::uint32_t intid) noexcept {
    if (gic::is_lpi(intid))
      return false;
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.active(f.index);
  }
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t intid, std::uint8_t priority) noexcept {
    if (gic::is_lpi(intid)) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, lpi_index(intid));
      return write_property(intid, i, gic::gicr::lpi_property(priority, (props_[i] & gic::gicr::lpi_prop_enable) != 0));
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.set_priority(f.index, priority);
  }
  [[nodiscard]] reloco::result<std::uint8_t> priority(std::uint32_t intid) noexcept {
    if (gic::is_lpi(intid)) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, lpi_index(intid));
      return static_cast<std::uint8_t>(props_[i] & 0xFC);
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    return f.regs.priority(f.index);
  }
  /** @brief Level (high) or edge (rising); `conform` leaves it. Active-low fails with `error::invalid_argument`, as
   * does level for an LPI (always edge). SGIs are always edge-triggered: left alone. */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t intid, hw::irq_config cfg) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const gic::detail::trigger_request t, gic::detail::trigger_from_config(cfg));
    if (gic::is_lpi(intid)) {
      RELOCO_RETURN_IF_ERROR(lpi_index(intid));
      return t == gic::detail::trigger_request::level ? reloco::unexpected(reloco::error::invalid_argument)
                                                      : reloco::result<void>{};
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    if (t == gic::detail::trigger_request::leave || intid < gic::sgi_count)
      return {};
    return f.regs.set_edge(f.index, t == gic::detail::trigger_request::edge);
  }

  /**
   * @brief Puts @p intid in a group. Secure world (two Security states): any of `gic::group0`,
   * `gic::group1_non_secure`, `gic::group1_secure`. One Security state: `group0` or `group1_non_secure` (Group 1).
   * Non-secure world: only `group1_non_secure`, anything else fails with `error::permission_denied`. LPIs are
   * always `group1_non_secure`.
   */
  [[nodiscard]] reloco::result<void> set_group(std::uint32_t intid, hw::irq_security_domain domain) noexcept {
    if (domain != gic::group0 && domain != gic::group1_non_secure && domain != gic::group1_secure)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (gic::is_lpi(intid)) {
      RELOCO_RETURN_IF_ERROR(lpi_index(intid));
      return domain == gic::group1_non_secure ? reloco::result<void>{}
                                              : reloco::unexpected(reloco::error::invalid_argument);
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    switch (mode_) {
    case gic::detail::mode::non_secure:
      return domain == gic::group1_non_secure ? reloco::result<void>{}
                                              : reloco::unexpected(reloco::error::permission_denied);
    case gic::detail::mode::single:
      if (domain == gic::group1_secure)
        return reloco::unexpected(reloco::error::invalid_argument);
      return f.regs.set_group(f.index, domain != gic::group0, false, false);
    case gic::detail::mode::secure:
      break;
    }
    return f.regs.set_group(f.index, domain != gic::group0, domain == gic::group1_secure, true);
  }
  /** @brief The group of @p intid. In the Non-secure world every visible interrupt reads as Non-secure Group 1. */
  [[nodiscard]] reloco::result<hw::irq_security_domain> group(std::uint32_t intid) noexcept {
    if (gic::is_lpi(intid)) {
      RELOCO_RETURN_IF_ERROR(lpi_index(intid));
      return gic::group1_non_secure;
    }
    RELOCO_ASSIGN_OR_RETURN(const frame f, frame_of(intid));
    if (mode_ == gic::detail::mode::non_secure)
      return gic::group1_non_secure;
    return f.regs.group(f.index, mode_ == gic::detail::mode::secure);
  }

  /** @brief Whether @p intid is routed through `GICD_IROUTER` (an SPI or extended SPI the GIC implements). LPIs are
   * routed by the ITS. */
  [[nodiscard]] bool routable(std::uint32_t intid) const noexcept {
    if (!initialized_ || !table_.map().slot_of(intid))
      return false;
    return (intid >= gic::spi_base && intid < info_.lines) || gic::is_ext_spi(intid);
  }
  /** @brief Routes (extended) SPI @p intid to logical CPU @p cpu (one that ran `try_init`/`try_init_cpu`). */
  [[nodiscard]] reloco::result<void> set_target(std::uint32_t intid, std::size_t cpu) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (!routable(intid))
      return reloco::unexpected(gic::is_lpi(intid) ? reloco::error::unsupported_operation
                                                   : reloco::error::invalid_argument);
    if (cpu >= cpus_.size() || !cpus_[cpu].valid)
      return reloco::unexpected(reloco::error::not_found);
    return dist_.write64(irouter(intid), cpus_[cpu].mpidr);
  }
  /** @brief Routes (extended) SPI @p intid to the calling CPU. */
  [[nodiscard]] reloco::result<void> route_to_current(std::uint32_t intid) noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (!routable(intid))
      return reloco::unexpected(reloco::error::invalid_argument);
    return dist_.write64(irouter(intid), gic::gicd::affinity_of_mpidr(cpu_.mpidr()));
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
  /** @brief Puts @p intid in `own_group()` (an LPI: Non-secure Group 1) with that group's priority; returns the
   * group. */
  [[nodiscard]] reloco::result<hw::irq_security_domain> claim(std::uint32_t intid) noexcept {
    const hw::irq_security_domain domain = gic::is_lpi(intid) ? gic::group1_non_secure : own_group();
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
    Sync::before_sgi();
    // One pass per cluster: the first unsent target names the cluster, every target in it joins its list.
    for (std::size_t first = 0; first < cpus_.size(); ++first) {
      if (!cpus_[first].valid || !gic::detail::mask_has(targets, first) || was_sent(targets, first))
        continue;
      const std::uint64_t cluster = cpus_[first].mpidr & ~std::uint64_t{0xFF};
      const std::uint32_t rs = static_cast<std::uint32_t>(cpus_[first].mpidr & 0xFF) / 16;
      std::uint16_t list = 0;
      for (std::size_t c = first; c < cpus_.size(); ++c) {
        if (!cpus_[c].valid || !gic::detail::mask_has(targets, c))
          continue;
        const std::uint32_t aff0 = static_cast<std::uint32_t>(cpus_[c].mpidr & 0xFF);
        if ((cpus_[c].mpidr & ~std::uint64_t{0xFF}) != cluster || aff0 / 16 != rs)
          continue;
        list = static_cast<std::uint16_t>(list | (1u << (aff0 % 16)));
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
  /** @brief Ends an interrupt `acknowledge` returned (a no-op for a spurious one): `ICC_EOIR0/1`, which with
   * `split_eoi` only drops the running priority. */
  void end_of_interrupt(gicv3_ack ack) noexcept {
    if (ack.is_spurious())
      return;
    if (ack.group0)
      cpu_.write_eoir0(ack.intid);
    else
      cpu_.write_eoir1(ack.intid);
  }
  /** @brief With `split_eoi`, on the CPU that acknowledged it: deactivates an interrupt whose priority was dropped
   * (`ICC_DIR`). LPIs have nothing to deactivate. */
  [[nodiscard]] reloco::result<void> deactivate(gicv3_ack ack) noexcept {
    if (ack.is_spurious() || gic::is_lpi(ack.intid))
      return {};
    if (!cfg_.split_eoi)
      return reloco::unexpected(reloco::error::invalid_argument);
    cpu_.write_dir(ack.intid);
    Sync::isb();
    return {};
  }

  /** @brief From a handler running under `dispatch()`: the rest of the work runs later (in a thread); the interrupt
   * must not fire again until `complete_deferred` (see the @file docs). */
  void defer_to_thread() noexcept { defer_ = deferral::thread; }
  /** @brief From a handler running under `dispatch()` with `split_eoi`: leave the interrupt active for someone else
   * to deactivate (e.g. a guest, through a hardware list register). */
  void defer_deactivation() noexcept {
    if (cfg_.split_eoi)
      defer_ = deferral::deactivation;
  }
  /** @brief The thread an interrupt was deferred to is done: unmask it (EOImode 0; only if @p unmask, so a source
   * disabled meanwhile stays so) or deactivate it (EOImode 1; from any CPU for SPIs, on the CPU that took it for
   * PPIs). Nothing for LPIs. */
  [[nodiscard]] reloco::result<void> complete_deferred(std::uint32_t intid, bool unmask = true) noexcept {
    if (gic::is_lpi(intid))
      return lpi_index(intid).has_value() ? reloco::result<void>{} : reloco::unexpected(reloco::error::out_of_range);
    if (cfg_.split_eoi)
      return set_active(intid, false);
    return unmask ? set_enabled(intid, true) : reloco::result<void>{};
  }
  /** @brief For a caller's own dispatch loop (`irqc_ref::pre_ithread`): masks @p intid before it is ended, in
   * EOImode 0. With `split_eoi` the interrupt stays active instead, so nothing is done. */
  [[nodiscard]] reloco::result<void> mask_for_thread(std::uint32_t intid) noexcept {
    if (cfg_.split_eoi || gic::is_lpi(intid))
      return {};
    return set_enabled(intid, false);
  }

  /** @brief Acknowledges, handles and ends interrupts until none is pending (at most @p limit); call from the IRQ
   * and FIQ vectors. */
  gic::dispatch_result dispatch(std::uint32_t limit = 64) noexcept {
    gic::dispatch_result out;
    for (std::uint32_t i = 0; i < limit; ++i) {
      const gicv3_ack ack = acknowledge();
      if (ack.is_spurious())
        break;
      defer_ = deferral::none;
      if (table_.dispatch(ack.intid))
        ++out.handled;
      else
        ++out.unhandled;
      finish(ack);
    }
    return out;
  }

  // ------------------------------------------------------------------
  // For irqc_ref
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>>
  source(std::uint32_t intid) & noexcept RELOCO_LIFETIMEBOUND {
    return table_.try_get(intid);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t) && = delete;
  /** @brief MSI vector @p vector is LPI `8192 + vector` (after `try_init_lpis`). */
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>>
  msi_source(std::uint32_t vector) & noexcept RELOCO_LIFETIMEBOUND {
    if (!lpis_ready_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (vector >= table_.lpis())
      return reloco::unexpected(reloco::error::not_found);
    return table_.try_get(gic::lpi_base + vector);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> msi_source(std::uint32_t) && = delete;

  [[nodiscard]] reloco::result<hw::irqc_capabilities> capabilities() const noexcept {
    hw::irqc_capabilities c;
    c.max_sources = table_.sources() + table_.lpis();
    c.supports_fdt_mapping = true;
    c.supports_gsi_mapping = true;
    c.supports_msi_mapping = lpis_ready_;
    c.supports_affinity = true;
    c.supports_security_domains = mode_ != gic::detail::mode::non_secure;
    c.supports_ipi = true;
    c.supports_percpu_sources = true;
    return c;
  }

private:
  struct frame {
    gic::detail::intid_regs regs;
    std::uint32_t index = 0; ///< The interrupt's index in the frame's arrays.
    std::uint64_t rd = 0;
    bool redistributor = false;
  };
  /** Which groups this driver owns on this CPU. */
  enum class own : std::uint8_t { el3_secure, el1_secure, non_secure, single };
  enum class sgi_register : std::uint8_t { sgi0r, sgi1r, asgi1r };
  enum class deferral : std::uint8_t { none, thread, deactivation };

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

  /** Masks a thread-deferred interrupt (EOImode 0), ends it, and deactivates it (EOImode 1) unless deferred. */
  void finish(gicv3_ack ack) noexcept {
    const bool lpi = gic::is_lpi(ack.intid);
    if (defer_ == deferral::thread && !cfg_.split_eoi && !lpi)
      (void)set_enabled(ack.intid, false);
    end_of_interrupt(ack);
    if (cfg_.split_eoi && !lpi && defer_ == deferral::none)
      (void)deactivate(ack);
    defer_ = deferral::none;
  }

  [[nodiscard]] reloco::result<void> check(std::uint32_t intid) const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (gic::is_lpi(intid))
      return lpi_index(intid).has_value() ? reloco::result<void>{} : reloco::unexpected(reloco::error::out_of_range);
    if (!table_.map().slot_of(intid))
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }
  [[nodiscard]] reloco::result<std::uint32_t> lpi_index(std::uint32_t intid) const noexcept {
    if (!lpis_ready_)
      return reloco::unexpected(reloco::error::invalid_argument);
    const std::uint32_t i = intid - gic::lpi_base;
    if (i >= table_.lpis() || i >= props_.size())
      return reloco::unexpected(reloco::error::out_of_range);
    return i;
  }

  /** The frame holding @p intid's registers: the distributor for (extended) SPIs, the calling CPU's `SGI_base`
   * otherwise. */
  [[nodiscard]] reloco::result<frame> frame_of(std::uint32_t intid) const noexcept {
    RELOCO_RETURN_IF_ERROR(check(intid));
    if (gic::is_ext_spi(intid))
      return frame{dist_ext_, intid - gic::ext_spi_base, 0, false};
    if (intid >= gic::spi_base && !gic::is_ext_ppi(intid))
      return frame{dist_, intid, 0, false};
    RELOCO_ASSIGN_OR_RETURN(const std::size_t cpu, current_cpu());
    const std::uint32_t index = intid < gic::private_count ? intid : gic::private_count + (intid - gic::ext_ppi_base);
    const std::uint64_t rd = cpus_[cpu].rd;
    return frame{gic::detail::intid_regs(regs_, rd + gic::gicr::sgi_frame), index, rd, true};
  }
  [[nodiscard]] static std::uint32_t irouter(std::uint32_t intid) noexcept {
    return gic::is_ext_spi(intid) ? gic::gicd::irouter_e_of(intid) : gic::gicd::irouter_of(intid);
  }

  /** Whether a CPU before @p cpu in @p targets shares its cluster (and range) and so was sent to already. */
  [[nodiscard]] bool was_sent(reloco::span<const std::uint64_t> targets, std::size_t cpu) const noexcept {
    const std::uint64_t key = cpus_[cpu].mpidr & ~std::uint64_t{0x0F};
    for (std::size_t c = 0; c < cpu; ++c)
      if (cpus_[c].valid && gic::detail::mask_has(targets, c) && (cpus_[c].mpidr & ~std::uint64_t{0x0F}) == key)
        return true;
    return false;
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

  [[nodiscard]] reloco::result<void> save_spi_word(const gic::detail::intid_regs &r, const gic::detail::reg_offsets &o,
                                                   std::uint32_t w, std::uint32_t first_intid,
                                                   gic::detail::context_cursor<std::uint32_t> &c) const noexcept {
    RELOCO_RETURN_IF_ERROR(gic::detail::word_context::save(r, o, w, true, c));
    for (std::uint32_t i = 0; i < 32; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t route, dist_.read64(irouter(first_intid + i)));
      RELOCO_RETURN_IF_ERROR(c.put(static_cast<std::uint32_t>(route)));
      RELOCO_RETURN_IF_ERROR(c.put(static_cast<std::uint32_t>(route >> 32)));
    }
    return {};
  }
  [[nodiscard]] reloco::result<void>
  restore_spi_word(const gic::detail::intid_regs &r, const gic::detail::reg_offsets &o, std::uint32_t w,
                   std::uint32_t first_intid, gic::detail::context_cursor<const std::uint32_t> &c) const noexcept {
    RELOCO_RETURN_IF_ERROR(gic::detail::word_context::restore(r, o, w, true, false, c));
    for (std::uint32_t i = 0; i < 32; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, c.get());
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, c.get());
      RELOCO_RETURN_IF_ERROR(dist_.write64(irouter(first_intid + i), (std::uint64_t{hi} << 32) | lo));
    }
    return {};
  }

  /** Points logical CPU @p cpu's redistributor at the configuration table and the pending table at @p pending
   * (zeroed when @p zeroed) and enables its LPIs. */
  [[nodiscard]] reloco::result<void> enable_lpis(std::size_t cpu, std::uint64_t pending, bool zeroed) noexcept {
    namespace g = gic::gicr;
    const gic::detail::intid_regs r(regs_, cpus_[cpu].rd);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, r.read32(g::ctlr));
    const std::uint64_t cached =
        (g::cache_write_back << g::baser_inner_cache_shift) | (g::inner_shareable << g::baser_shareability_shift);
    const std::uint64_t prop = (props_bus_ & g::baser_address_mask) | (lpi_bits_ - 1) | cached;
    RELOCO_ASSIGN_OR_RETURN(const bool prop_shared, write_baser(r, g::propbaser, prop));
    const std::uint64_t pend = (pending & g::pendbaser_address_mask) | cached | (zeroed ? g::pendbaser_ptz : 0);
    RELOCO_ASSIGN_OR_RETURN(const bool pend_shared, write_baser(r, g::pendbaser, pend));
    noncoherent_ = noncoherent_ || !prop_shared || !pend_shared;
    if (noncoherent_)
      Sync::clean(props_.data(), props_.size());
    Sync::publish();
    cpus_[cpu].pending_table = pending;
    RELOCO_RETURN_IF_ERROR(r.write32(g::ctlr, ctlr | g::ctlr_enable_lpis));
    return wait_rwp_redistributor(cpus_[cpu].rd);
  }

  /** Rewrites LPI @p intid's configuration byte and has the GIC reread it. */
  [[nodiscard]] reloco::result<void> write_property(std::uint32_t intid, std::uint32_t i, std::uint8_t value) noexcept {
    props_[i] = value;
    if (noncoherent_)
      Sync::clean(&props_[i], 1);
    Sync::publish();
    if (info_.direct_lpi) {
      for (const gicv3_cpu &c : cpus_) {
        if (!c.valid)
          continue;
        const gic::detail::intid_regs r(regs_, c.rd);
        RELOCO_RETURN_IF_ERROR(r.write64(gic::gicr::invlpir, intid));
        RELOCO_RETURN_IF_ERROR(wait_syncr(c.rd));
      }
      return {};
    }
    if (const reloco::optional<gic::lpi_invalidator &> inv = invalidators_.front())
      return inv->invalidate_lpis();
    return {};
  }

  /** Writes a `PROPBASER`/`PENDBASER`; if it reads back Non-shareable (a GIC that does not snoop), rewrites it
   * Non-cacheable. Returns whether the GIC kept it shareable. */
  [[nodiscard]] reloco::result<bool> write_baser(const gic::detail::intid_regs &r, std::uint32_t offset,
                                                 std::uint64_t value) const noexcept {
    namespace g = gic::gicr;
    RELOCO_RETURN_IF_ERROR(r.write64(offset, value));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t back, r.read64(offset));
    if ((back & g::baser_shareability_mask) != 0)
      return true;
    const std::uint64_t nc = (value & ~(std::uint64_t{7} << g::baser_inner_cache_shift) & ~g::baser_shareability_mask) |
                             (g::cache_non_cacheable << g::baser_inner_cache_shift);
    RELOCO_RETURN_IF_ERROR(r.write64(offset, nc));
    return false;
  }

  /** Calls @p f(rd, GICR_TYPER) for every redistributor frame, in region order, until it returns true. */
  template <typename F> [[nodiscard]] reloco::result<void> walk(F &&f) const noexcept {
    for (const gic::redistributor_region &region : regions_) {
      std::uint64_t rd = region.base;
      for (std::uint32_t n = 0; n < 4096; ++n) {
        const gic::detail::intid_regs r(regs_, rd);
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pidr2, r.read32(gic::gicr::pidr2));
        const std::uint32_t rev = gic::gicd::arch_rev(pidr2);
        if (rev != 3 && rev != 4)
          break;
        RELOCO_ASSIGN_OR_RETURN(const std::uint64_t typer, r.read64(gic::gicr::typer));
        if (f(rd, typer))
          return {};
        if ((typer & gic::gicr::typer_last) != 0)
          break;
        rd += region.stride != 0
                  ? region.stride
                  : ((typer & gic::gicr::typer_vlpis) != 0 ? gic::gicr::stride_v4 : gic::gicr::stride_v3);
        if (region.size != 0 && rd - region.base >= region.size)
          break;
      }
    }
    return {};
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
    return wait_clear(rd, gic::gicr::ctlr, gic::gicr::ctlr_rwp);
  }
  [[nodiscard]] reloco::result<void> wait_syncr(std::uint64_t rd) const noexcept {
    return wait_clear(rd, gic::gicr::syncr, gic::gicr::syncr_busy);
  }
  [[nodiscard]] reloco::result<void> wait_clear(std::uint64_t rd, std::uint32_t offset,
                                                std::uint32_t bit) const noexcept {
    const gic::detail::intid_regs r(regs_, rd);
    for (std::uint32_t i = 0; i < poll_limit; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, r.read32(offset));
      if ((v & bit) == 0)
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
    const bool clear_modifier = mode_ != gic::detail::mode::non_secure;
    for (std::uint32_t word = 1; word < info_.lines / 32; ++word) {
      RELOCO_RETURN_IF_ERROR(dist_.reset_word(word, true, clear_modifier, cfg_.non_secure_priority));
      for (std::uint32_t i = 0; i < 32; ++i)
        RELOCO_RETURN_IF_ERROR(dist_.write64(d::irouter_of(word * 32 + i), self));
    }
    for (std::uint32_t word = 0; word < info_.ext_spis / 32; ++word) {
      RELOCO_RETURN_IF_ERROR(dist_ext_.reset_word(word, true, clear_modifier, cfg_.non_secure_priority));
      for (std::uint32_t i = 0; i < 32; ++i)
        RELOCO_RETURN_IF_ERROR(dist_.write64(d::irouter_e_of(gic::ext_spi_base + word * 32 + i), self));
    }
    RELOCO_RETURN_IF_ERROR(wait_rwp_distributor());
    return write_dist_ctlr(are | enable);
  }

  /** Clears `GICR_WAKER.ProcessorSleep` and waits for `ChildrenAsleep` to clear. In the Non-secure world of a GIC
   * with two Security states the register is Secure only (reads as zero, writes ignored): firmware wakes it. */
  [[nodiscard]] reloco::result<void> wake(std::uint64_t rd) const noexcept {
    const gic::detail::intid_regs r(regs_, rd);
    RELOCO_RETURN_IF_ERROR(r.modify32(gic::gicr::waker, gic::gicr::waker_processor_sleep, 0));
    return wait_clear(rd, gic::gicr::waker, gic::gicr::waker_children_asleep);
  }

  /** System-register access at every level from this one down, priority mask open, EOImode as configured, own
   * groups on. */
  [[nodiscard]] reloco::result<void> init_cpu_interface() noexcept {
    namespace i = gic::icc;
    using el = gic::exception_level;
    if (el_ == el::el3) {
      cpu_.write_sre(el::el3, cpu_.read_sre(el::el3) | i::sre_sre | i::sre_dfb | i::sre_dib | i::sre_enable);
      Sync::isb();
    }
    if (el_ == el::el2) {
      cpu_.write_sre(el::el2, cpu_.read_sre(el::el2) | i::sre_sre | i::sre_enable);
      Sync::isb();
    }
    cpu_.write_sre(el::el1, cpu_.read_sre(el::el1) | i::sre_sre);
    Sync::isb();
    if ((cpu_.read_sre(el_) & i::sre_sre) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);

    cpu_.write_pmr(0xFF);
    if (el_ == el::el3) {
      const std::uint64_t modes = i::ctlr_el3_eoimode_el3 | i::ctlr_el3_eoimode_el1s | i::ctlr_el3_eoimode_el1ns;
      // EOImode_EL3 covers EL3 (AArch64) and Monitor mode; when EL3 is AArch32 the other Secure PL1 modes (SVC,
      // IRQ, FIQ: EL3 too) follow the Secure ICC_CTLR.EOImode, i.e. EOImode_EL1S.
      const std::uint64_t split = i::ctlr_el3_eoimode_el3 | i::ctlr_el3_eoimode_el1s;
      cpu_.write_ctlr_el3((cpu_.read_ctlr_el3() & ~modes) | (cfg_.split_eoi ? split : 0));
    } else {
      cpu_.write_ctlr((cpu_.read_ctlr() & ~i::ctlr_eoimode) | (cfg_.split_eoi ? i::ctlr_eoimode : 0));
    }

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
  gic::detail::intid_regs dist_ext_;
  reloco::array<gic::redistributor_region, 1> own_region_{};
  reloco::span<const gic::redistributor_region> regions_;
  CpuInterface cpu_;
  gic::config cfg_{};
  gicv3_info info_{};
  gic::detail::mode mode_ = gic::detail::mode::single;
  gic::exception_level el_ = gic::exception_level::el1;
  bool initialized_ = false;
  deferral defer_ = deferral::none;
  reloco::span<gicv3_cpu> cpus_{};
  gic::detail::line_table table_;
  // LPIs.
  bool lpis_ready_ = false;
  bool noncoherent_ = false;
  std::uint32_t lpi_bits_ = 0;
  reloco::span<std::uint8_t> props_{};
  std::uint64_t props_bus_ = 0;
  gic::lpi_invalidator::list invalidators_{};
};

} // namespace structo::arch::arm

/** @brief `irqc_ref` support for `gicv3`: see `gic::detail::irqc_glue`. */
template <typename CpuInterface, typename Sync>
struct structo::hw::irqc_traits<structo::arch::arm::gicv3<CpuInterface, Sync>>
    : structo::arch::arm::gic::detail::irqc_glue<structo::arch::arm::gicv3<CpuInterface, Sync>> {};
