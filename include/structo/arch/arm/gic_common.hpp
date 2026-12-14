// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gic_common.hpp
 * @brief What the GICv2 and GICv3 drivers (`gicv2.hpp`, `gicv3.hpp`) share: the Security state a driver runs in
 * (`gic::world`), the interrupt groups as `hw::irq_security_domain` values, the driver configuration, devicetree
 * interrupt specifiers, the barriers the drivers need, and the per-INTID line table behind `irqc_ref`.
 *
 * ## Worlds and groups
 *
 * A GIC with two Security states (`GICD_TYPER.SecurityExtn`) puts every interrupt in a group, and the group decides
 * which Security state handles it:
 *
 * | Domain | Group | Handled by | Signalled as |
 * |---|---|---|---|
 * | `gic::group0` (0) | Group 0 | the Secure world (EL3, Monitor mode, or Secure EL1 when allowed) | FIQ (GICv2: when
 * `FIQEn`) | | `gic::group1_non_secure` (1) | Non-secure Group 1 | the Non-secure world (the REE) | IRQ in Non-secure
 * state | | `gic::group1_secure` (2) | Secure Group 1 (GICv3 only) | Secure EL1 (a TEE) | IRQ in Secure EL1 |
 *
 * A driver is told which world it runs in (`gic::config::security`); it finds out by itself whether the GIC has
 * two Security states. The combinations:
 *
 * - **Secure world, two Security states** (TrustZone firmware, a TEE): the driver owns the grouping. Initializing
 *   the distributor puts every interrupt in Non-secure Group 1, so the Non-secure world gets whatever the Secure
 *   world does not claim; `setup_intr` claims a source for the Secure world (Group 0 on GICv2 and at EL3, Secure
 *   Group 1 at Secure EL1 on GICv3), and `assign_security_domain` hands it to either group.
 * - **Non-secure world, two Security states** (the REE under TrustZone firmware): only Non-secure Group 1 is
 *   visible. Grouping, Secure interrupts and the Secure halves of the registers are out of reach; asking for a
 *   domain other than `group1_non_secure` fails with `error::permission_denied`.
 * - **A single Security state** (a GICv2 without the Security Extensions, a GICv3 with `GICD_CTLR.DS` set, e.g.
 *   QEMU's `virt` board without `secure=on`): both groups are the driver's, whichever world it was told. Sources
 *   go to Group 1 on GICv3 and to Group 0 on GICv2 (signalled as IRQ unless `config::group0` says FIQ), as Linux
 *   does.
 *
 * ## Barriers
 *
 * `native_sync` is the barrier policy the drivers default to: `dsb ishst` before an SGI is sent (so what the
 * sender wrote is visible to the CPUs it interrupts), `isb` after a system register write that must take effect
 * before the next instruction. On a host build (tests against a model) it is a compiler barrier only.
 */

#include "gic_regs.hpp"

#include "../../hw/irqc_ref.hpp"
#include "../../io_address.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

namespace structo::arch::arm::gic {

/** @brief The Security state the driver's code runs in. */
enum class world : std::uint8_t {
  secure,     ///< EL3 / Monitor mode, or Secure EL1 / Secure PL1.
  non_secure, ///< Non-secure EL1/EL2 / PL1/Hyp: the REE.
};

/** @brief The exception level a GICv3 CPU interface is driven from (AArch32: PL1 = EL1, Hyp = EL2, Monitor mode
 * and, when EL3 is AArch32, every Secure PL1 mode = EL3). */
enum class exception_level : std::uint8_t { el1 = 1, el2 = 2, el3 = 3 };

/** @brief Group 0: Secure, signalled as FIQ. */
inline constexpr hw::irq_security_domain group0{0};
/** @brief Non-secure Group 1 (on a GIC with a single Security state: Group 1). */
inline constexpr hw::irq_security_domain group1_non_secure{1};
/** @brief Secure Group 1 (GICv3 with two Security states only). */
inline constexpr hw::irq_security_domain group1_secure{2};

/** @brief How a GICv2 CPU interface signals Group 0 (`GICC_CTLR.FIQEn`). GICv3 always signals it as FIQ. */
enum class group0_signal : std::uint8_t {
  automatic, ///< FIQ in the Secure world of a GIC with two Security states (TrustZone), IRQ otherwise.
  fiq,
  irq,
};

/** @brief Driver settings for `gicv2::try_init`/`gicv3::try_init`. */
struct RELOCO_COPYABLE config {
  /** @brief The world this code runs in. */
  world security = world::non_secure;
  /** @brief Initialize the distributor (once, on the boot CPU). Leave false on secondary CPUs, or when firmware
   * has set the distributor up and must not be disturbed. */
  bool init_distributor = true;
  /** @brief GICv2, Secure world or a single Security state: how Group 0 is signalled. */
  group0_signal group0 = group0_signal::automatic;
  /** @brief Priority given to interrupts the Secure world claims; below 0x80, above every Non-secure one. */
  std::uint8_t secure_priority = 0x40;
  /** @brief Priority given to Non-secure (and single-Security-state) interrupts. A Non-secure write is stored as
   * `0x80 | (value >> 1)` by the GIC. */
  std::uint8_t non_secure_priority = 0xA0;
};

/** @brief What a devicetree `interrupts` specifier names: the INTID and its trigger. */
struct RELOCO_COPYABLE fdt_interrupt {
  std::uint32_t intid = 0;
  hw::irq_config trigger{};
};

/**
 * @brief Decodes a GIC devicetree interrupt specifier (`#interrupt-cells = <3>`, or 4 with a PPI partition): cell
 * 0 is the type (0 = SPI, 1 = PPI), cell 1 the number within the type, cell 2 the flags (1 = rising edge, 2 =
 * falling edge, 4 = high level, 8 = low level; GICv2 PPIs also carry a CPU mask in bits [15:8], ignored here).
 * Fails with `error::invalid_argument` for fewer than 3 cells, an unknown or extended type, or a number out of range.
 */
[[nodiscard]] inline reloco::result<fdt_interrupt> decode_fdt(reloco::span<const std::uint32_t> cells) noexcept {
  if (cells.size() < 3)
    return reloco::unexpected(reloco::error::invalid_argument);
  fdt_interrupt out;
  const std::uint32_t number = cells[1];
  switch (cells[0]) {
  case 0:
    if (number > max_spi_intid - spi_base)
      return reloco::unexpected(reloco::error::invalid_argument);
    out.intid = spi_base + number;
    break;
  case 1:
    if (number >= private_count - ppi_base)
      return reloco::unexpected(reloco::error::invalid_argument);
    out.intid = ppi_base + number;
    break;
  default:
    return reloco::unexpected(reloco::error::invalid_argument); // Extended SPI/PPI ranges are not supported.
  }
  switch (cells[2] & 0xF) {
  case 1:
    out.trigger = {hw::irq_trigger::edge, hw::irq_polarity::active_high};
    break;
  case 2:
    out.trigger = {hw::irq_trigger::edge, hw::irq_polarity::active_low};
    break;
  case 4:
    out.trigger = {hw::irq_trigger::level, hw::irq_polarity::active_high};
    break;
  case 8:
    out.trigger = {hw::irq_trigger::level, hw::irq_polarity::active_low};
    break;
  default:
    break; // 0: leave the trigger to the hardware.
  }
  return out;
}

/** @brief What `dispatch()` found: how many interrupts it handled, and how many it acknowledged with no handler
 * (or outside the driver's line table). */
struct RELOCO_COPYABLE dispatch_result {
  std::uint32_t handled = 0;
  std::uint32_t unhandled = 0;
};

// ============================================================================
// Barriers
// ============================================================================

/** @brief The barriers the drivers issue, for the architecture being compiled for (see the @file docs). */
struct native_sync {
  /** @brief Orders earlier memory writes before a following SGI request. */
  static void before_sgi() noexcept {
#if defined(__aarch64__) || defined(__arm__)
    asm volatile("dsb ishst" ::: "memory");
#else
    asm volatile("" ::: "memory");
#endif
  }
  /** @brief Makes an earlier system register write take effect. */
  static void isb() noexcept {
#if defined(__aarch64__) || defined(__arm__)
    asm volatile("isb" ::: "memory");
#else
    asm volatile("" ::: "memory");
#endif
  }
};

namespace detail {

// ============================================================================
// One frame's interrupt registers
// ============================================================================

/**
 * The registers a GIC keeps per INTID, at the same offsets in the distributor (`GICD_*`) and in a GICv3
 * redistributor's `SGI_base` frame (`GICR_*0`): group, enable, pending, active, priority, trigger and group
 * modifier. `base` is the frame's offset in the register space.
 */
class RELOCO_POINTER intid_regs {
public:
  using space = io_space_ref<device_io_space>;

  constexpr intid_regs() noexcept = default;
  constexpr intid_regs(space regs, std::uint64_t base) noexcept : regs_(regs), base_(base) {}

  [[nodiscard]] reloco::result<std::uint32_t> read32(std::uint32_t offset) const noexcept {
    return regs_.read(io_address<std::uint32_t, device_io_space>{base_ + offset});
  }
  [[nodiscard]] reloco::result<void> write32(std::uint32_t offset, std::uint32_t value) const noexcept {
    return regs_.write(io_address<std::uint32_t, device_io_space>{base_ + offset}, value);
  }
  [[nodiscard]] reloco::result<std::uint8_t> read8(std::uint32_t offset) const noexcept {
    return regs_.read(io_address<std::uint8_t, device_io_space>{base_ + offset});
  }
  [[nodiscard]] reloco::result<void> write8(std::uint32_t offset, std::uint8_t value) const noexcept {
    return regs_.write(io_address<std::uint8_t, device_io_space>{base_ + offset}, value);
  }
  /** A 64-bit register as two 32-bit accesses, low word first (allowed for every GIC 64-bit register, and the
   * only form an AArch32 CPU can issue). */
  [[nodiscard]] reloco::result<std::uint64_t> read64(std::uint32_t offset) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, read32(offset));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, read32(offset + 4));
    return (std::uint64_t{hi} << 32) | lo;
  }
  [[nodiscard]] reloco::result<void> write64(std::uint32_t offset, std::uint64_t value) const noexcept {
    RELOCO_RETURN_IF_ERROR(write32(offset, static_cast<std::uint32_t>(value)));
    return write32(offset + 4, static_cast<std::uint32_t>(value >> 32));
  }
  [[nodiscard]] reloco::result<void> modify32(std::uint32_t offset, std::uint32_t clear,
                                              std::uint32_t set) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, read32(offset));
    return write32(offset, (old & ~clear) | set);
  }

  /** Sets (`ISENABLER`) or clears (`ICENABLER`) @p intid's enable: write-one registers, no read needed. */
  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t intid, bool enabled) const noexcept {
    return write32(bit_word(enabled ? gicd::isenabler : gicd::icenabler, intid), bit_mask(intid));
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t intid) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, read32(bit_word(gicd::isenabler, intid)));
    return (v & bit_mask(intid)) != 0;
  }
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t intid, bool pending) const noexcept {
    return write32(bit_word(pending ? gicd::ispendr : gicd::icpendr, intid), bit_mask(intid));
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t intid) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, read32(bit_word(gicd::ispendr, intid)));
    return (v & bit_mask(intid)) != 0;
  }
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t intid, std::uint8_t priority) const noexcept {
    return write8(gicd::ipriorityr + intid, priority);
  }
  [[nodiscard]] reloco::result<std::uint8_t> priority(std::uint32_t intid) const noexcept {
    return read8(gicd::ipriorityr + intid);
  }
  /** Sets @p intid edge- (true) or level-triggered (false). SGIs are always edge-triggered: ignored for them. */
  [[nodiscard]] reloco::result<void> set_edge(std::uint32_t intid, bool edge) const noexcept {
    if (intid < sgi_count)
      return {};
    const std::uint32_t bit = 2u << pair_shift(intid);
    return modify32(pair_word(gicd::icfgr, intid), bit, edge ? bit : 0);
  }
  [[nodiscard]] reloco::result<bool> edge(std::uint32_t intid) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, read32(pair_word(gicd::icfgr, intid)));
    return (v & (2u << pair_shift(intid))) != 0;
  }
  /** `IGROUPR` bit (1 = Group 1) and, when @p with_modifier, `IGRPMODR` bit (with Group 1: 1 = Secure Group 1). */
  [[nodiscard]] reloco::result<void> set_group(std::uint32_t intid, bool group1, bool modifier,
                                               bool with_modifier) const noexcept {
    const std::uint32_t m = bit_mask(intid);
    RELOCO_RETURN_IF_ERROR(modify32(bit_word(gicd::igroupr, intid), m, group1 ? m : 0));
    if (with_modifier)
      return modify32(bit_word(gicd::igrpmodr, intid), m, modifier ? m : 0);
    return {};
  }
  [[nodiscard]] reloco::result<hw::irq_security_domain> group(std::uint32_t intid, bool with_modifier) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t g, read32(bit_word(gicd::igroupr, intid)));
    if ((g & bit_mask(intid)) == 0)
      return group0;
    if (with_modifier) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t mod, read32(bit_word(gicd::igrpmodr, intid)));
      if ((mod & bit_mask(intid)) != 0)
        return group1_secure;
    }
    return group1_non_secure;
  }

  /** Disables, clears and gives defaults to the 32 INTIDs of word @p word: group (all Group 1 or all Group 0),
   * priority, level trigger for PPIs/SPIs. Used when initializing a frame. */
  [[nodiscard]] reloco::result<void> reset_word(std::uint32_t word, bool group1, bool clear_modifier,
                                                std::uint8_t priority) const noexcept {
    RELOCO_RETURN_IF_ERROR(write32(gicd::icenabler + word * 4, 0xFFFFFFFFu));
    RELOCO_RETURN_IF_ERROR(write32(gicd::icpendr + word * 4, 0xFFFFFFFFu));
    RELOCO_RETURN_IF_ERROR(write32(gicd::icactiver + word * 4, 0xFFFFFFFFu));
    RELOCO_RETURN_IF_ERROR(write32(gicd::igroupr + word * 4, group1 ? 0xFFFFFFFFu : 0u));
    if (clear_modifier)
      RELOCO_RETURN_IF_ERROR(write32(gicd::igrpmodr + word * 4, 0));
    const std::uint32_t prio4 = 0x01010101u * priority;
    for (std::uint32_t i = 0; i < 8; ++i)
      RELOCO_RETURN_IF_ERROR(write32(gicd::ipriorityr + word * 32 + i * 4, prio4));
    // Level trigger for SPIs; PPI trigger bits are often fixed, written anyway (ignored where read-only). SGIs'
    // configuration word (ICFGR0) is read-only.
    if (word == 0)
      return write32(gicd::icfgr + 4, 0);
    RELOCO_RETURN_IF_ERROR(write32(gicd::icfgr + word * 8, 0));
    return write32(gicd::icfgr + word * 8 + 4, 0);
  }

private:
  space regs_{};
  std::uint64_t base_ = 0;
};

// ============================================================================
// The line table behind irqc_ref
// ============================================================================

/** One `irq_source` per INTID below @p N, numbered by INTID. */
template <std::size_t N> class line_table {
  static_assert(N >= private_count && N <= max_intids, "a GIC line table covers 32..1020 INTIDs");

public:
  line_table() noexcept : lines_(make(std::make_index_sequence<N>{})) {}
  line_table(const line_table &) = delete;
  line_table &operator=(const line_table &) = delete;

  [[nodiscard]] static constexpr std::size_t size() noexcept { return N; }

  /** The source for @p intid, or `error::not_found` outside the table. */
  [[nodiscard]] reloco::result<std::reference_wrapper<hw::irq_source>>
  try_get(std::uint32_t intid) & noexcept RELOCO_LIFETIMEBOUND {
    if (intid >= N)
      return reloco::unexpected(reloco::error::not_found);
    return std::ref(lines_[intid]);
  }

  /** Calls the handler of @p intid; false if it has none or is outside the table. */
  bool dispatch(std::uint32_t intid) noexcept {
    if (intid >= N || !lines_[intid].has_handler())
      return false;
    lines_[intid].dispatch();
    return true;
  }

private:
  template <std::size_t... I> static reloco::array<hw::irq_source, N> make(std::index_sequence<I...>) noexcept {
    return {{hw::irq_source(static_cast<std::uint32_t>(I))...}};
  }

  reloco::array<hw::irq_source, N> lines_;
};

/** Whether @p words (bitmask words, CPU `i` in word `i / 64`) has CPU @p cpu set. */
[[nodiscard]] inline bool mask_has(reloco::span<const std::uint64_t> words, std::size_t cpu) noexcept {
  const std::size_t w = cpu / 64;
  return w < words.size() && ((words[w] >> (cpu % 64)) & 1u) != 0;
}

/** What an `irq_config` asks of a GIC's `ICFGR`. */
enum class trigger_request : std::uint8_t { leave, level, edge };

/** GIC triggers are rising edge or high level: the active-low polarities fail with `error::invalid_argument`. */
[[nodiscard]] inline reloco::result<trigger_request> trigger_from_config(hw::irq_config cfg) noexcept {
  if (cfg.polarity == hw::irq_polarity::active_low)
    return reloco::unexpected(reloco::error::invalid_argument);
  switch (cfg.trigger) {
  case hw::irq_trigger::conform:
    return trigger_request::leave;
  case hw::irq_trigger::edge:
    return trigger_request::edge;
  case hw::irq_trigger::level:
    return trigger_request::level;
  }
  return trigger_request::leave;
}

/** The three Security situations a driver can be in (see the @file docs). */
enum class mode : std::uint8_t {
  secure,     ///< Secure world, two Security states: owns the grouping.
  non_secure, ///< Non-secure world, two Security states: Non-secure Group 1 only.
  single,     ///< One Security state: both groups.
};

[[nodiscard]] constexpr mode mode_of(world w, bool two_security_states) noexcept {
  if (!two_security_states)
    return mode::single;
  return w == world::secure ? mode::secure : mode::non_secure;
}

/**
 * `irqc_traits` for a GIC driver, written once against the members both drivers provide: `lines()`,
 * `table()`, `set_enabled`, `set_trigger`, `claim`, `route_to_current`, `set_target`, `set_group`,
 * `default_priority`, `set_priority`, `send_sgi` and `capabilities`.
 */
template <typename Driver> struct irqc_glue {
  static reloco::result<void> enable_intr(Driver &d, hw::irq_source &src) noexcept {
    RELOCO_RETURN_IF_ERROR(d.set_enabled(src.irq(), true));
    src.set_enabled(true);
    return {};
  }
  static reloco::result<void> disable_intr(Driver &d, hw::irq_source &src) noexcept {
    RELOCO_RETURN_IF_ERROR(d.set_enabled(src.irq(), false));
    src.set_enabled(false);
    return {};
  }
  /** Disables the source, sets its trigger, claims it for the driver's world (group and priority), routes an
   * SPI to the calling CPU, registers the handler and enables it. */
  static reloco::result<void> setup_intr(Driver &d, hw::irq_source &src, hw::irq_config cfg,
                                         reloco::function_ref<void(hw::irq_source &)> handler) noexcept {
    const std::uint32_t intid = src.irq();
    RELOCO_RETURN_IF_ERROR(disable_intr(d, src));
    RELOCO_RETURN_IF_ERROR(d.set_trigger(intid, cfg));
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_security_domain domain, d.claim(intid));
    src.set_security_domain(domain);
    if (intid >= spi_base)
      RELOCO_RETURN_IF_ERROR(d.route_to_current(intid));
    src.set_config(cfg);
    src.set_handler(handler);
    return enable_intr(d, src);
  }
  static reloco::result<void> teardown_intr(Driver &d, hw::irq_source &src) noexcept {
    RELOCO_RETURN_IF_ERROR(disable_intr(d, src));
    src.clear_handler();
    return {};
  }
  /** Resolves a devicetree specifier (recording its trigger in the source) or a flat INTID (`gsi`). */
  static reloco::result<std::reference_wrapper<hw::irq_source>> map_intr(Driver &d,
                                                                         const hw::irq_map_data &data) noexcept {
    std::uint32_t intid = 0;
    hw::irq_config trigger{};
    bool has_trigger = false;
    switch (data.kind) {
    case hw::irq_map_kind::fdt: {
      RELOCO_ASSIGN_OR_RETURN(const fdt_interrupt fi, decode_fdt(reloco::span<const std::uint32_t>(
                                                          data.fdt_cells.data(), data.fdt_cell_count)));
      intid = fi.intid;
      trigger = fi.trigger;
      has_trigger = true;
      break;
    }
    case hw::irq_map_kind::gsi:
      intid = data.gsi;
      break;
    case hw::irq_map_kind::msi:
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    if (intid >= d.lines())
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::reference_wrapper<hw::irq_source> src, d.table().try_get(intid));
    if (has_trigger)
      src.get().set_config(trigger);
    return src;
  }
  static reloco::result<void> assign_cpu(Driver &d, hw::irq_source &src, std::size_t cpu) noexcept {
    RELOCO_RETURN_IF_ERROR(d.set_target(src.irq(), cpu));
    src.set_target_cpu(cpu);
    return {};
  }
  /** Moves the source to another group, with that group's default priority. */
  static reloco::result<void> assign_security_domain(Driver &d, hw::irq_source &src,
                                                     hw::irq_security_domain domain) noexcept {
    RELOCO_RETURN_IF_ERROR(d.set_group(src.irq(), domain));
    RELOCO_RETURN_IF_ERROR(d.set_priority(src.irq(), d.default_priority(domain)));
    src.set_security_domain(domain);
    return {};
  }
  static reloco::result<void> send_ipi(Driver &d, reloco::span<const std::uint64_t> target_mask,
                                       hw::irq_security_domain domain, std::uint32_t ipi_id) noexcept {
    return d.send_sgi(ipi_id, target_mask, domain);
  }
  static reloco::result<hw::irqc_capabilities> capabilities(Driver &d) noexcept { return d.capabilities(); }
};

} // namespace detail

} // namespace structo::arch::arm::gic
