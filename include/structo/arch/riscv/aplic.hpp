// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file aplic.hpp
 * @brief `structo::arch::riscv::aplic`: a driver for one interrupt domain of the RISC-V AIA's Advanced
 * Platform-Level Interrupt Controller, adapted to `structo::hw::irqc_ref`, in direct delivery mode (per-hart
 * interrupt delivery controls, like a PLIC) or MSI delivery mode (wired interrupts forwarded as MSIs to IMSICs).
 *
 * @code
 * namespace riscv = structo::arch::riscv;
 * // QEMU virt (aia=aplic): the machine-level root domain at 0x0c00'0000, the supervisor-level one at 0x0d00'0000.
 * static riscv::aplic<> root(regs, 0x0c00'0000);
 * static const riscv::aplic_hart harts[] = {{0, 0}};      // hart 0 is hart index 0 (its IDC)
 * auto info = root.probe(96);
 * static riscv::irq::line lines[1024];
 * (void)root.try_init({}, {reloco::span<riscv::irq::line>(lines, info->sources + 1), harts});
 *
 * structo::hw::irqc_ref pic(root);
 * auto uart = pic.map_intr(structo::hw::irq_map_data::from_gsi(10));
 * (void)pic.setup_intr(*uart, {structo::hw::irq_trigger::level, structo::hw::irq_polarity::active_high}, on_uart);
 * (void)root.delegate(11, 0);                              // source 11 to child domain 0 (supervisor level)
 * (void)root.dispatch();                                   // from the external interrupt trap (direct mode)
 *
 * // MSI delivery: sources become IMSIC identities (source + eiid_base) of the target hart's interrupt file.
 * riscv::aplic_config msi;
 * msi.delivery = riscv::aplic_delivery::msi;
 * (void)s_domain.try_init(msi, {...});
 * (void)s_domain.connect(imsic);                           // imsic.dispatch() now runs the APLIC's handlers
 * @endcode
 *
 * Sources take every trigger the APLIC knows (edge rising/falling, level high/low). Sources delegated to a child
 * domain are the child's: the parent's calls on them fail with `error::permission_denied`. `set_pending` works for
 * edge sources (and, in MSI mode, for asserted level sources). In MSI mode a level source that stays asserted after
 * its handler is pended again, as the specification asks of software. The domain has no IPIs (an IMSIC has).
 */

#include "irq_common.hpp"

#include "../../hw/irqc_ref.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>

namespace structo::arch::riscv {

/** @brief APLIC register map (one interrupt domain). */
namespace aplic_regs {
inline constexpr std::uint64_t domaincfg = 0x0;
inline constexpr std::uint32_t domaincfg_ie = 1u << 8;
inline constexpr std::uint32_t domaincfg_dm = 1u << 2; ///< MSI delivery mode.
inline constexpr std::uint32_t domaincfg_be = 1u << 0;
inline constexpr std::uint64_t sourcecfg = 0x4; ///< Source 1; 4 bytes per source.
inline constexpr std::uint32_t sourcecfg_d = 1u << 10;
inline constexpr std::uint32_t sourcecfg_child_mask = 0x3FF;
inline constexpr std::uint32_t sourcecfg_sm_mask = 0x7;
inline constexpr std::uint32_t sm_inactive = 0, sm_detached = 1, sm_edge_rise = 4, sm_edge_fall = 5, sm_level_high = 6,
                               sm_level_low = 7;
inline constexpr std::uint64_t mmsiaddrcfg = 0x1BC0;
inline constexpr std::uint64_t mmsiaddrcfgh = 0x1BC4;
inline constexpr std::uint64_t smsiaddrcfg = 0x1BC8;
inline constexpr std::uint64_t smsiaddrcfgh = 0x1BCC;
inline constexpr std::uint32_t msiaddrcfgh_lock = 1u << 31;
inline constexpr std::uint32_t msiaddrcfgh_hhxs_shift = 24;
inline constexpr std::uint32_t msiaddrcfgh_lhxs_shift = 20;
inline constexpr std::uint32_t msiaddrcfgh_hhxw_shift = 16;
inline constexpr std::uint32_t msiaddrcfgh_lhxw_shift = 12;
inline constexpr std::uint32_t msiaddrcfgh_ppn_mask = 0xFFF;
inline constexpr std::uint64_t setip = 0x1C00;
inline constexpr std::uint64_t setipnum = 0x1CDC;
inline constexpr std::uint64_t in_clrip = 0x1D00;
inline constexpr std::uint64_t clripnum = 0x1DDC;
inline constexpr std::uint64_t setie = 0x1E00;
inline constexpr std::uint64_t setienum = 0x1EDC;
inline constexpr std::uint64_t clrie = 0x1F00;
inline constexpr std::uint64_t clrienum = 0x1FDC;
inline constexpr std::uint64_t target = 0x3004; ///< Source 1; 4 bytes per source.
inline constexpr std::uint32_t target_hart_shift = 18;
inline constexpr std::uint32_t target_hart_mask = 0x3FFF;
inline constexpr std::uint32_t target_guest_shift = 12;
inline constexpr std::uint32_t target_eiid_mask = 0x7FF;
inline constexpr std::uint32_t target_iprio_mask = 0xFF;
inline constexpr std::uint64_t idc = 0x4000; ///< Per hart index, 32 bytes apart:
inline constexpr std::uint64_t idc_stride = 32;
inline constexpr std::uint64_t idelivery = 0x00;
inline constexpr std::uint64_t iforce = 0x04;
inline constexpr std::uint64_t ithreshold = 0x08;
inline constexpr std::uint64_t topi = 0x18;
inline constexpr std::uint64_t claimi = 0x1C;
inline constexpr std::uint32_t topi_id_shift = 16;
inline constexpr std::uint32_t topi_id_mask = 0x3FF;
inline constexpr std::uint32_t max_sources = 1023;
} // namespace aplic_regs

/** @brief How the domain delivers interrupts. */
enum class aplic_delivery : std::uint8_t {
  direct, ///< Per-hart interrupt delivery controls (IDCs) signal the harts' external interrupt.
  msi,    ///< Each source is sent as an MSI to its target hart's IMSIC.
};

/** @brief A hart and its hart index in the domain (its IDC in direct mode; the MSI address geometry's index). */
struct aplic_hart {
  std::uint32_t hart = 0;
  std::uint32_t index = 0;
};

/** @brief Where the root domain sends MSIs: the IMSICs' layout (the AIA's `*msiaddrcfg*`), for MSI mode. */
struct aplic_msi_addresses {
  std::uint64_t machine_base = 0;    ///< Machine-level interrupt file of hart index 0.
  std::uint64_t supervisor_base = 0; ///< Supervisor-level interrupt file of hart index 0.
  std::uint32_t lhxs = 0;            ///< log2(pages per hart) at machine level...
  std::uint32_t supervisor_lhxs = 0; ///< ... and at supervisor level (guest files).
  std::uint32_t lhxw = 0;            ///< Bits of the hart index within a group.
  std::uint32_t hhxw = 0;            ///< Bits of the group number.
  std::uint32_t hhxs = 0;            ///< The group number starts at address bit hhxs + 24 (as the AIA encodes it).
  bool lock = false;                 ///< Lock them until reset.
};

/** @brief What `aplic::probe` found. */
struct aplic_info {
  std::uint32_t sources = 0;   ///< The highest source this domain can use (sources are 1 .. sources).
  std::uint32_t max_iprio = 0; ///< Direct mode: the lowest-priority `IPRIO` (1 is the highest priority).
  bool direct = false;         ///< Direct delivery mode is implemented.
  bool msi = false;            ///< MSI delivery mode is implemented.
  bool msi_addresses_locked = false;
};

/** @brief How `aplic::try_init` sets the domain up. */
struct aplic_config {
  aplic_delivery delivery = aplic_delivery::direct;
  /** Make every source not delegated to a child inactive, disabled and not pending. */
  bool init_domain = true;
  /** Direct mode: the `IPRIO` sources are given (1 = highest). */
  std::uint32_t default_priority = 1;
  /** MSI mode: source `s` is sent as identity `s + eiid_base`. */
  std::uint32_t eiid_base = 0;
  /** Root domain in MSI mode: program the MSI addresses (`msi_addresses`). Firmware normally has. */
  bool program_msi_addresses = false;
  aplic_msi_addresses msi_addresses{};
};

/** @brief The caller's storage: lines for sources 0 .. `aplic_info::sources`, and the harts' indices. */
struct RELOCO_POINTER aplic_storage {
  reloco::span<irq::line> lines;
  reloco::span<const aplic_hart> harts;
};

/** @brief RISC-V APLIC interrupt-domain driver (see the @file docs). */
template <typename Sync = irq::native_sync, typename Hart = irq::single_hart> class aplic {
public:
  aplic(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t base) noexcept : regs_(regs, base) {}

  aplic(const aplic &) = delete;
  aplic &operator=(const aplic &) = delete;
  aplic(aplic &&) = delete;
  aplic &operator=(aplic &&) = delete;

  /**
   * @brief Finds the sources this domain can use, up to @p ndev (the devicetree's `riscv,num-sources`): a source's
   * `sourcecfg` is writable (or already set); one neither implemented nor delegated to this domain reads 0. Also the
   * delivery modes and the `IPRIO` bits. Before `try_init`: it writes registers and puts back what it found.
   */
  [[nodiscard]] reloco::result<aplic_info> probe(std::uint32_t ndev = aplic_regs::max_sources) const noexcept {
    namespace a = aplic_regs;
    aplic_info info;
    if (ndev > a::max_sources)
      ndev = a::max_sources;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t dcfg, regs_.read(a::domaincfg));
    RELOCO_RETURN_IF_ERROR(regs_.write(a::domaincfg, dcfg & ~a::domaincfg_ie));
    for (std::uint32_t s = 1; s <= ndev; ++s) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, regs_.read(sourcecfg_reg(s)));
      if (old != 0) {
        info.sources = s;
        continue;
      }
      RELOCO_RETURN_IF_ERROR(regs_.write(sourcecfg_reg(s), a::sm_detached));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t back, regs_.read(sourcecfg_reg(s)));
      if (back != 0) {
        info.sources = s;
        if (info.max_iprio == 0) { // A detached source's target is writable: find the IPRIO bits.
          RELOCO_RETURN_IF_ERROR(regs_.write(target_reg(s), a::target_iprio_mask));
          RELOCO_ASSIGN_OR_RETURN(const std::uint32_t t, regs_.read(target_reg(s)));
          info.max_iprio = t & a::target_iprio_mask;
          RELOCO_RETURN_IF_ERROR(regs_.write(target_reg(s), 0));
        }
      }
      RELOCO_RETURN_IF_ERROR(regs_.write(sourcecfg_reg(s), 0));
    }
    RELOCO_RETURN_IF_ERROR(regs_.write(a::domaincfg, a::domaincfg_dm));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t with_dm, regs_.read(a::domaincfg));
    RELOCO_RETURN_IF_ERROR(regs_.write(a::domaincfg, 0));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t without_dm, regs_.read(a::domaincfg));
    info.msi = (with_dm & a::domaincfg_dm) != 0;
    info.direct = (without_dm & a::domaincfg_dm) == 0;
    RELOCO_RETURN_IF_ERROR(regs_.write(a::domaincfg, dcfg));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t msih, regs_.read(a::mmsiaddrcfgh));
    info.msi_addresses_locked = (msih & a::msiaddrcfgh_lock) != 0;
    if (info.max_iprio == 0)
      info.max_iprio = a::target_iprio_mask;
    if (info.sources == 0)
      return reloco::unexpected(reloco::error::not_found);
    return info;
  }

  /** @brief Probes, binds @p storage, sets the domain up (see `aplic_config`), then the calling hart's IDC. */
  [[nodiscard]] reloco::result<void> try_init(const aplic_config &cfg,
                                              aplic_storage storage RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                              std::uint32_t ndev = aplic_regs::max_sources) noexcept {
    namespace a = aplic_regs;
    RELOCO_ASSIGN_OR_RETURN(info_, probe(ndev));
    const bool msi = cfg.delivery == aplic_delivery::msi;
    if ((msi && !info_.msi) || (!msi && !info_.direct))
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (!msi && (cfg.default_priority == 0 || cfg.default_priority > info_.max_iprio))
      return reloco::unexpected(reloco::error::invalid_argument);
    if (msi && reloco::saturating_sum(cfg.eiid_base, info_.sources) > a::target_eiid_mask)
      return reloco::unexpected(reloco::error::invalid_argument);
    cfg_ = cfg;
    harts_ = storage.harts;
    table_.bind(storage.lines, info_.sources);
    initialized_ = true;
    const std::uint32_t dm = msi ? a::domaincfg_dm : 0;
    RELOCO_RETURN_IF_ERROR(regs_.write(a::domaincfg, dm));
    if (msi && cfg.program_msi_addresses)
      RELOCO_RETURN_IF_ERROR(write_msi_addresses(cfg.msi_addresses));
    if (cfg.init_domain) {
      for (std::uint32_t s = 1; s <= info_.sources; ++s) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sc, regs_.read(sourcecfg_reg(s)));
        if ((sc & a::sourcecfg_d) == 0)
          RELOCO_RETURN_IF_ERROR(regs_.write(sourcecfg_reg(s), a::sm_inactive));
      }
      for (std::uint32_t w = 0; w < irq::detail::bitmap_words(info_.sources); ++w) {
        RELOCO_RETURN_IF_ERROR(regs_.write(a::clrie + std::uint64_t{w} * 4, 0xFFFF'FFFFu));
        RELOCO_RETURN_IF_ERROR(regs_.write(a::in_clrip + std::uint64_t{w} * 4, 0xFFFF'FFFFu));
      }
    }
    RELOCO_RETURN_IF_ERROR(regs_.write(a::domaincfg, dm | a::domaincfg_ie));
    return try_init_hart();
  }

  /** @brief Direct mode: the calling hart's IDC (after `try_init` on the boot hart), delivering with no threshold.
   * MSI mode: nothing (the hart's IMSIC is set up by its own driver). */
  [[nodiscard]] reloco::result<void> try_init_hart() const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (msi_mode())
      return {};
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t idc, current_idc());
    RELOCO_RETURN_IF_ERROR(regs_.write(idc + aplic_regs::iforce, 0));
    RELOCO_RETURN_IF_ERROR(regs_.write(idc + aplic_regs::ithreshold, 0));
    return regs_.write(idc + aplic_regs::idelivery, 1);
  }
  /** @brief Direct mode: stops delivery to the calling hart, before it goes offline. */
  [[nodiscard]] reloco::result<void> try_disable_hart() const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (msi_mode())
      return {};
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t idc, current_idc());
    return regs_.write(idc + aplic_regs::idelivery, 0);
  }

  [[nodiscard]] const aplic_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const aplic_info &info() const && = delete;
  [[nodiscard]] bool msi_mode() const noexcept { return cfg_.delivery == aplic_delivery::msi; }

  /**
   * @brief MSI mode: connects the domain to the IMSIC driver of its harts' interrupt files (`imsic.hpp`) at the
   * domain's level: its `dispatch()` hands identities `eiid_base + 1 .. eiid_base + sources` to this domain's
   * handlers, and enabling a source enables its identity in the calling hart's file.
   */
  template <typename Imsic>
  [[nodiscard]] reloco::result<void> connect(const Imsic &imsic RELOCO_LIFETIME_CAPTURE_BY_THIS) const noexcept
      RELOCO_LIFETIME_CAPTURE_BY(imsic) {
    RELOCO_RETURN_IF_ERROR(ready());
    if (!msi_mode())
      return reloco::unexpected(reloco::error::invalid_state);
    if (reloco::saturating_sum(cfg_.eiid_base, info_.sources) > imsic.info().ids)
      return reloco::unexpected(reloco::error::out_of_range);
    // Both drivers hold the other from here on (shared: their state is in cells).
    imsic_enable_.set(imsic_enable_fn(reloco::nontype<&Imsic::set_enabled>, imsic));
    imsic.set_forwarder(
        msi_forwarder{reloco::function_ref<bool(std::uint32_t)>(reloco::nontype<&aplic::forward>, *this),
                      cfg_.eiid_base + 1, info_.sources});
    return {};
  }

  // ------------------------------------------------------------------
  // Delegation to child domains
  // ------------------------------------------------------------------

  /** @brief Hands source @p id to child domain @p child (its number among this domain's children). */
  [[nodiscard]] reloco::result<void> delegate(std::uint32_t id, std::uint32_t child) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, any(id));
    if (child > aplic_regs::sourcecfg_child_mask)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_RETURN_IF_ERROR(regs_.write(aplic_regs::clrienum, id));
    RELOCO_RETURN_IF_ERROR(regs_.write(sourcecfg_reg(id), aplic_regs::sourcecfg_d | child));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t back, regs_.read(sourcecfg_reg(id)));
    if ((back & aplic_regs::sourcecfg_d) == 0) // No such child: D is read-only zero.
      return reloco::unexpected(reloco::error::not_found);
    src.set_enabled(false);
    src.set_security_domain(hw::irq_security_domain(static_cast<std::uint8_t>(child + 1)));
    return {};
  }
  /** @brief Takes source @p id back from its child domain (inactive: set it up again). */
  [[nodiscard]] reloco::result<void> undelegate(std::uint32_t id) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, any(id));
    RELOCO_RETURN_IF_ERROR(regs_.write(sourcecfg_reg(id), aplic_regs::sm_inactive));
    src.set_security_domain(hw::irq_security_domain{});
    return {};
  }
  /** @brief The child domain source @p id is delegated to, or none. */
  [[nodiscard]] reloco::result<reloco::optional<std::uint32_t>> delegated(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(any(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sc, regs_.read(sourcecfg_reg(id)));
    if ((sc & aplic_regs::sourcecfg_d) == 0)
      return reloco::optional<std::uint32_t>{};
    return reloco::optional<std::uint32_t>{sc & aplic_regs::sourcecfg_child_mask};
  }

  // ------------------------------------------------------------------
  // Per source
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t id, bool enabled) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    if (const reloco::optional<imsic_enable_fn> imsic_enable = imsic_enable_.get();
        enabled && msi_mode() && imsic_enable)
      RELOCO_RETURN_IF_ERROR((*imsic_enable)(cfg_.eiid_base + id, true));
    return regs_.write(enabled ? aplic_regs::setienum : aplic_regs::clrienum, id);
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    return bit(aplic_regs::setie, id);
  }
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t id, bool pending) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    return regs_.write(pending ? aplic_regs::setipnum : aplic_regs::clripnum, id);
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    return bit(aplic_regs::setip, id);
  }
  /** @brief The source mode for @p cfg: edge rising/falling, level high/low; `conform` keeps an active source's. */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t id, hw::irq_config cfg) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sc, regs_.read(sourcecfg_reg(id)));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sm,
                            irq::detail::source_mode_of(cfg, sc & aplic_regs::sourcecfg_sm_mask));
    return regs_.write(sourcecfg_reg(id), sm);
  }
  /** @brief Direct mode: `IPRIO` 1 (highest) .. `max_iprio`. MSI mode: `error::unsupported_operation` (the IMSIC
   * identity is the priority). */
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t id, std::uint32_t priority) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    if (msi_mode())
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (priority == 0 || priority > info_.max_iprio)
      return reloco::unexpected(reloco::error::out_of_range);
    return regs_.modify(target_reg(id), aplic_regs::target_iprio_mask, priority);
  }
  [[nodiscard]] reloco::result<std::uint32_t> priority(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    if (msi_mode())
      return reloco::unexpected(reloco::error::unsupported_operation);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t t, regs_.read(target_reg(id)));
    return t & aplic_regs::target_iprio_mask;
  }
  /** @brief Routes source @p id to hart @p hart: direct mode keeps its `IPRIO` (or gives the default); MSI mode
   * sends identity `id + eiid_base` to that hart's interrupt file. The source must be active (`set_trigger`). */
  [[nodiscard]] reloco::result<void> set_target(std::uint32_t id, std::uint32_t hart) const noexcept {
    namespace a = aplic_regs;
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, owned(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t index, hart_index(hart));
    std::uint32_t value = index << a::target_hart_shift;
    if (msi_mode()) {
      value |= cfg_.eiid_base + id;
    } else {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t t, regs_.read(target_reg(id)));
      const std::uint32_t iprio = t & a::target_iprio_mask;
      value |= iprio != 0 ? iprio : cfg_.default_priority;
    }
    RELOCO_RETURN_IF_ERROR(regs_.write(target_reg(id), value));
    src.set_target_cpu(hart);
    return {};
  }
  [[nodiscard]] reloco::result<void> route_to_current(std::uint32_t id) const noexcept {
    return set_target(id, Hart::current());
  }
  [[nodiscard]] reloco::result<void> claim(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(owned(id));
    return {};
  }

  /** @brief Direct mode: interrupts with `IPRIO` at or above @p threshold are not delivered to the calling hart;
   * 0 masks none. */
  [[nodiscard]] reloco::result<void> set_threshold(std::uint32_t threshold) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (msi_mode())
      return reloco::unexpected(reloco::error::unsupported_operation);
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t idc, current_idc());
    return regs_.write(idc + aplic_regs::ithreshold, threshold);
  }

  // ------------------------------------------------------------------
  // Taking interrupts
  // ------------------------------------------------------------------

  /** @brief Direct mode: claims (`claimi`) and handles the calling hart's interrupts until none is pending; for
   * the external interrupt trap. In MSI mode interrupts arrive through the IMSIC's `dispatch()`. */
  irq::dispatch_result dispatch() const noexcept {
    irq::dispatch_result r;
    if (!initialized_ || msi_mode())
      return r;
    const auto idc = current_idc();
    if (!idc)
      return r;
    for (;;) {
      const auto claimed = regs_.read(*idc + aplic_regs::claimi);
      if (!claimed)
        return r;
      const std::uint32_t id = (*claimed >> aplic_regs::topi_id_shift) & aplic_regs::topi_id_mask;
      if (id == 0)
        return r;
      const auto handled = handle(id);
      finish(id, handled, r);
    }
  }

  /** @brief From a handler: mask the source until its thread calls `complete_deferred`. */
  void defer_to_thread() const noexcept { deferred_.set(true); }
  /** @brief The thread is done with @p id: unmasks it if @p unmask (in MSI mode pending a still-asserted level
   * source again). */
  [[nodiscard]] reloco::result<void> complete_deferred(std::uint32_t id, bool unmask = true) const noexcept {
    RELOCO_RETURN_IF_ERROR(set_enabled(id, unmask));
    return unmask ? retrigger_level(id) : reloco::result<void>{};
  }
  [[nodiscard]] reloco::result<void> mask_for_thread(std::uint32_t id) noexcept { return set_enabled(id, false); }

  // ------------------------------------------------------------------
  // Suspend, resume and hart hotplug (see irq_common.hpp)
  // ------------------------------------------------------------------

  /** @brief Words `save`/`restore` use: `domaincfg`, every source's `sourcecfg` and `target`, the enables, and the
   * MSI addresses when the driver programs them. */
  [[nodiscard]] std::size_t context_words() const noexcept {
    return 1 + std::size_t{info_.sources} * 2 + irq::detail::bitmap_words(info_.sources) +
           (cfg_.program_msi_addresses ? 4 : 0);
  }
  /** @brief Words `save_hart`/`restore_hart` use: direct mode, the IDC's delivery and threshold. */
  [[nodiscard]] std::size_t hart_context_words() const noexcept { return msi_mode() ? 0 : 2; }

  /** @brief System suspend: saves the domain into @p words (delegations included). */
  [[nodiscard]] reloco::result<void> save(reloco::span<std::uint32_t> words) const noexcept {
    namespace a = aplic_regs;
    RELOCO_RETURN_IF_ERROR(ready());
    irq::detail::context_cursor<std::uint32_t> cur(words);
    RELOCO_RETURN_IF_ERROR(copy_out(a::domaincfg, cur));
    for (std::uint32_t s = 1; s <= info_.sources; ++s) {
      RELOCO_RETURN_IF_ERROR(copy_out(sourcecfg_reg(s), cur));
      RELOCO_RETURN_IF_ERROR(copy_out(target_reg(s), cur));
    }
    for (std::uint32_t w = 0; w < irq::detail::bitmap_words(info_.sources); ++w)
      RELOCO_RETURN_IF_ERROR(copy_out(a::setie + std::uint64_t{w} * 4, cur));
    if (cfg_.program_msi_addresses)
      for (const std::uint64_t reg : {a::mmsiaddrcfg, a::mmsiaddrcfgh, a::smsiaddrcfg, a::smsiaddrcfgh})
        RELOCO_RETURN_IF_ERROR(copy_out(reg, cur));
    return {};
  }
  /** @brief Resume (a parent domain before its children): writes back what `save` saved, the domain disabled
   * meanwhile. */
  [[nodiscard]] reloco::result<void> restore(reloco::span<const std::uint32_t> words) const noexcept {
    namespace a = aplic_regs;
    RELOCO_RETURN_IF_ERROR(ready());
    irq::detail::context_cursor<const std::uint32_t> cur(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t dcfg, cur.get());
    RELOCO_RETURN_IF_ERROR(regs_.write(a::domaincfg, dcfg & ~a::domaincfg_ie));
    for (std::uint32_t s = 1; s <= info_.sources; ++s) {
      RELOCO_RETURN_IF_ERROR(copy_in(sourcecfg_reg(s), cur));
      RELOCO_RETURN_IF_ERROR(copy_in(target_reg(s), cur));
    }
    for (std::uint32_t w = 0; w < irq::detail::bitmap_words(info_.sources); ++w) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t enables, cur.get());
      RELOCO_RETURN_IF_ERROR(regs_.write(a::clrie + std::uint64_t{w} * 4, ~enables));
      RELOCO_RETURN_IF_ERROR(regs_.write(a::setie + std::uint64_t{w} * 4, enables));
    }
    if (cfg_.program_msi_addresses) {
      // The lock bit last: once set (in mmsiaddrcfgh) nothing else is writable.
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t m, cur.get());
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t mh, cur.get());
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sl, cur.get());
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sh, cur.get());
      RELOCO_RETURN_IF_ERROR(regs_.write(a::mmsiaddrcfg, m));
      RELOCO_RETURN_IF_ERROR(regs_.write(a::smsiaddrcfg, sl));
      RELOCO_RETURN_IF_ERROR(regs_.write(a::smsiaddrcfgh, sh));
      RELOCO_RETURN_IF_ERROR(regs_.write(a::mmsiaddrcfgh, mh));
    }
    return regs_.write(a::domaincfg, dcfg);
  }
  /** @brief Hart going offline (direct mode): saves its IDC; follow with `try_disable_hart`. */
  [[nodiscard]] reloco::result<void> save_hart(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (msi_mode())
      return {};
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t idc, current_idc());
    irq::detail::context_cursor<std::uint32_t> cur(words);
    RELOCO_RETURN_IF_ERROR(copy_out(idc + aplic_regs::idelivery, cur));
    return copy_out(idc + aplic_regs::ithreshold, cur);
  }
  /** @brief Hart back online, on that hart: writes back its IDC. */
  [[nodiscard]] reloco::result<void> restore_hart(reloco::span<const std::uint32_t> words) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (msi_mode())
      return {};
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t idc, current_idc());
    irq::detail::context_cursor<const std::uint32_t> cur(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t delivery, cur.get());
    RELOCO_RETURN_IF_ERROR(copy_in(idc + aplic_regs::ithreshold, cur));
    RELOCO_RETURN_IF_ERROR(regs_.write(idc + aplic_regs::iforce, 0));
    return regs_.write(idc + aplic_regs::idelivery, delivery);
  }

  // ------------------------------------------------------------------
  // irqc_ref
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t id) const & noexcept {
    return table_.try_get(id);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t) && = delete;
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> msi_source(std::uint32_t) const noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  [[nodiscard]] hw::irqc_capabilities capabilities() const noexcept {
    hw::irqc_capabilities caps;
    caps.max_sources = table_.highest();
    caps.supports_fdt_mapping = true;
    caps.supports_gsi_mapping = true;
    caps.supports_affinity = true;
    caps.supports_security_domains = true;
    return caps;
  }

private:
  [[nodiscard]] static constexpr std::uint64_t sourcecfg_reg(std::uint32_t s) noexcept {
    return aplic_regs::sourcecfg + (std::uint64_t{s} - 1) * 4;
  }
  [[nodiscard]] static constexpr std::uint64_t target_reg(std::uint32_t s) noexcept {
    return aplic_regs::target + (std::uint64_t{s} - 1) * 4;
  }

  [[nodiscard]] reloco::result<void> ready() const noexcept {
    return initialized_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::invalid_argument);
  }
  /** Source @p id, delegated or not. */
  [[nodiscard]] reloco::result<const hw::irq_source &> any(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    const reloco::optional<const hw::irq_source &> src = table_.get(id);
    if (!src)
      return reloco::unexpected(reloco::error::out_of_range);
    return *src;
  }
  /** Source @p id, if this domain has it (not delegated to a child). */
  [[nodiscard]] reloco::result<const hw::irq_source &> owned(std::uint32_t id) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, any(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sc, regs_.read(sourcecfg_reg(id)));
    if ((sc & aplic_regs::sourcecfg_d) != 0)
      return reloco::unexpected(reloco::error::permission_denied);
    return src;
  }
  [[nodiscard]] reloco::result<bool> bit(std::uint64_t array, std::uint32_t id) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t w, regs_.read(array + std::uint64_t{irq::detail::word_of(id)} * 4));
    return (w & irq::detail::bit_of(id)) != 0;
  }
  [[nodiscard]] reloco::result<std::uint32_t> hart_index(std::uint32_t hart) const noexcept {
    for (const aplic_hart &h : harts_)
      if (h.hart == hart)
        return h.index;
    return reloco::unexpected(reloco::error::not_found);
  }
  [[nodiscard]] reloco::result<std::uint64_t> current_idc() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t index, hart_index(Hart::current()));
    return aplic_regs::idc + std::uint64_t{index} * aplic_regs::idc_stride;
  }

  [[nodiscard]] reloco::result<void> write_msi_addresses(const aplic_msi_addresses &m) const noexcept {
    namespace a = aplic_regs;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t mh, regs_.read(a::mmsiaddrcfgh));
    if ((mh & a::msiaddrcfgh_lock) != 0)
      return reloco::unexpected(reloco::error::permission_denied);
    const std::uint64_t mppn = m.machine_base >> 12;
    const std::uint64_t sppn = m.supervisor_base >> 12;
    RELOCO_RETURN_IF_ERROR(regs_.write(a::mmsiaddrcfg, static_cast<std::uint32_t>(mppn)));
    RELOCO_RETURN_IF_ERROR(regs_.write(a::smsiaddrcfg, static_cast<std::uint32_t>(sppn)));
    RELOCO_RETURN_IF_ERROR(
        regs_.write(a::smsiaddrcfgh, (static_cast<std::uint32_t>(sppn >> 32) & a::msiaddrcfgh_ppn_mask) |
                                         (m.supervisor_lhxs << a::msiaddrcfgh_lhxs_shift)));
    return regs_.write(a::mmsiaddrcfgh, (static_cast<std::uint32_t>(mppn >> 32) & a::msiaddrcfgh_ppn_mask) |
                                            (m.lhxw << a::msiaddrcfgh_lhxw_shift) |
                                            (m.hhxw << a::msiaddrcfgh_hhxw_shift) |
                                            (m.lhxs << a::msiaddrcfgh_lhxs_shift) |
                                            (m.hhxs << a::msiaddrcfgh_hhxs_shift) | (m.lock ? a::msiaddrcfgh_lock : 0));
  }

  /** Runs @p id's handler; false if it has none. */
  bool handle(std::uint32_t id) const noexcept {
    deferred_.set(false);
    return table_.dispatch(id);
  }
  /** After a handler: masks the source if it had none or was deferred; pends an asserted level source again. */
  void finish(std::uint32_t id, bool handled, irq::dispatch_result &r) const noexcept {
    if (handled)
      ++r.handled;
    else
      ++r.unhandled;
    if (!handled || deferred_.get()) {
      (void)regs_.write(aplic_regs::clrienum, id);
      if (!handled)
        if (const reloco::optional<const hw::irq_source &> src = table_.get(id))
          src->set_enabled(false);
      return;
    }
    (void)retrigger_level(id);
  }
  /** MSI mode: a level source is sent once per assertion; one still asserted after its handler is pended again
   * (`setipnum` only pends a level source whose input is asserted). */
  [[nodiscard]] reloco::result<void> retrigger_level(std::uint32_t id) const noexcept {
    if (!msi_mode())
      return {};
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t sc, regs_.read(sourcecfg_reg(id)));
    const std::uint32_t sm = sc & aplic_regs::sourcecfg_sm_mask;
    if ((sc & aplic_regs::sourcecfg_d) != 0 || (sm != aplic_regs::sm_level_high && sm != aplic_regs::sm_level_low))
      return {};
    return regs_.write(aplic_regs::setipnum, id);
  }
  /** `msi_forwarder` entry: identity @p eiid of the connected IMSIC. */
  bool forward(std::uint32_t eiid) const noexcept {
    const std::uint32_t id = eiid - cfg_.eiid_base;
    irq::dispatch_result r;
    const bool handled = handle(id);
    finish(id, handled, r);
    return handled;
  }

  [[nodiscard]] reloco::result<void> copy_out(std::uint64_t reg,
                                              irq::detail::context_cursor<std::uint32_t> &cur) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.read(reg));
    return cur.put(v);
  }
  [[nodiscard]] reloco::result<void> copy_in(std::uint64_t reg,
                                             irq::detail::context_cursor<const std::uint32_t> &cur) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, cur.get());
    return regs_.write(reg, v);
  }

  irq::detail::regs32 regs_;
  aplic_config cfg_{};
  aplic_info info_{};
  reloco::span<const aplic_hart> harts_{};
  irq::detail::line_table table_;
  using imsic_enable_fn = reloco::function_ref<reloco::result<void>(std::uint32_t, bool)>;
  /// The connected IMSIC's `set_enabled` (MSI mode), set by `connect`.
  reloco::cell<reloco::optional<imsic_enable_fn>> imsic_enable_{};
  bool initialized_ = false;
  /// Set by a handler (through `defer_to_thread`) while `dispatch` runs it.
  reloco::cell<bool> deferred_{false};
};

} // namespace structo::arch::riscv

template <typename Sync, typename Hart>
struct structo::hw::irqc_traits<structo::arch::riscv::aplic<Sync, Hart>>
    : structo::arch::riscv::irq::detail::irqc_glue<structo::arch::riscv::aplic<Sync, Hart>> {
  /** Domain 0 keeps (or takes back) the source; domain `n + 1` delegates it to child domain `n`. */
  static reloco::result<void> assign_security_domain(structo::arch::riscv::aplic<Sync, Hart> &d,
                                                     const structo::hw::irq_source &src,
                                                     structo::hw::irq_security_domain domain) noexcept {
    if (domain.value() == 0)
      return d.undelegate(src.irq());
    return d.delegate(src.irq(), domain.value() - 1u);
  }
};
