// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gic_common.hpp
 * @brief What the GIC drivers (`gicv2.hpp`, `gicv3.hpp`, `gicv3_its.hpp`) share: the Security state a driver runs
 * in (`gic::world`), the interrupt groups as `hw::irq_security_domain` values, the driver configuration, the
 * storage a caller hands a driver (`gic::line`, `gic::dma_buffer`), devicetree interrupt specifiers, the barriers
 * the drivers need, and the per-INTID machinery behind `irqc_ref`.
 *
 * ## Worlds and groups
 *
 * A GIC with two Security states (`GICD_TYPER.SecurityExtn`) puts every interrupt in a group, and the group decides
 * which Security state handles it:
 *
 * - `gic::group0` (0): Group 0, handled by the Secure world (EL3, Monitor mode), signalled as FIQ (GICv2: when
 *   `FIQEn`).
 * - `gic::group1_non_secure` (1): Non-secure Group 1, handled by the Non-secure world (the REE), signalled as IRQ in
 *   Non-secure state. LPIs are always in this group.
 * - `gic::group1_secure` (2): Secure Group 1 (GICv3 only), handled by Secure EL1 (a TEE).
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
 * ## Storage
 *
 * The drivers size nothing at compile time. `probe()` reads what the hardware implements, and the caller passes
 * storage sized from it to `try_init`: an array of `gic::line` (one per INTID slot; the driver constructs the
 * `irq_source` in each, numbered with its INTID), per-CPU records, and for LPIs and the ITS, memory the GIC reads
 * itself (`gic::dma_buffer`). The storage must outlive the driver; a shorter `gic::line` array leaves the INTIDs past
 * its end without a source (still acknowledged and ended, counted as unhandled).
 *
 * ## Ending interrupts
 *
 * With `config::split_eoi` false (EOImode 0), ending an interrupt drops the running priority and deactivates it in
 * one write. With it true (EOImode 1), the two are separate: `dispatch()` drops the priority after the handler, then
 * deactivates, unless the handler called `defer_deactivation()` (an interrupt forwarded to a virtual machine through
 * a hardware list register, which the guest deactivates, or one finished later by a thread: `deactivate(intid)`).
 *
 * ## Suspend, resume and CPU hotplug
 *
 * Each driver saves what power loss would erase into caller storage sized from what it probed, and writes it back:
 * the distributor for a system suspend (`distributor_context_words()`, `save_distributor`, `restore_distributor`),
 * one CPU's private interrupts for a CPU going offline (`cpu_context_words()`, `save_cpu`, `restore_cpu`, which also
 * re-initializes the CPU interface from the configuration). Saved: groups, enables, active state, priorities,
 * triggers, routing and the control register; not pending state (a level interrupt is re-asserted by its device,
 * and writing `ISPENDR` would latch a false one). Save when no interrupt is mid-handling.
 *
 * ## Barriers
 *
 * `native_sync` is the barrier policy the drivers default to: `dsb ishst` before an SGI is sent and before the GIC is
 * told to read memory the CPU wrote (`publish`), `isb` after a system register write that must take effect before
 * the next instruction, and a data-cache clean by address for table memory the GIC reads without snooping the CPU's
 * caches (`clean`). On a host build (tests against a model) the barriers are compiler barriers and `clean` does
 * nothing.
 */

#include "gic_regs.hpp"

#include "../../hw/irqc_ref.hpp"
#include "../../io_address.hpp"
#include "../../io_space_ref.hpp"
#include "../../phys_addr.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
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

/**
 * @brief One INTID's slot in the caller's storage: empty until the driver's `try_init` constructs the `irq_source`
 * in it, numbered with the INTID it stands for. An array of these, sized from `probe()`, is the driver's line table.
 */
using line = reloco::optional<hw::irq_source>;

/** @brief Memory the GIC reads or writes itself (LPI tables, ITS tables and command queue): the CPU's view of it and
 * the address the GIC uses (the same when there is no IOMMU between them). Owned by the caller. */
struct RELOCO_POINTER dma_buffer {
  reloco::span<std::uint8_t> cpu{};
  phys_addr<void, dma_bus_space> bus{};

  [[nodiscard]] std::size_t size() const noexcept { return cpu.size(); }
  [[nodiscard]] bool aligned_to(std::uint64_t alignment) const noexcept { return (bus.value & (alignment - 1)) == 0; }
};

/** @brief How a GICv2 CPU interface signals Group 0 (`GICC_CTLR.FIQEn`). GICv3 always signals it as FIQ. */
enum class group0_signal : std::uint8_t {
  automatic, ///< FIQ in the Secure world of a GIC with two Security states (TrustZone), IRQ otherwise.
  fiq,
  irq,
};

/** @brief Driver settings for `gicv2::try_init`/`gicv3::try_init`. */
struct config {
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
  /** @brief Reset this CPU's SGIs and PPIs (and extended PPIs) in `try_init`/`try_init_cpu`. Leave false where
   * someone else owns them, e.g. a guest whose distributor and redistributors are emulated by its hypervisor. */
  bool init_private = true;
  /** @brief EOImode 1: priority drop and deactivation are separate (see the @file docs). */
  bool split_eoi = false;
};

/** @brief What a devicetree `interrupts` specifier names: the INTID and its trigger. */
struct fdt_interrupt {
  std::uint32_t intid = 0;
  hw::irq_config trigger{};
};

/**
 * @brief Decodes a GIC devicetree interrupt specifier (`#interrupt-cells = <3>`, or 4 with a PPI partition): cell
 * 0 is the type (0 = SPI, 1 = PPI, 2 = extended SPI, 3 = extended PPI), cell 1 the number within the type, cell 2 the
 * flags (1 = rising edge, 2 = falling edge, 4 = high level, 8 = low level; GICv2 PPIs also carry a CPU mask in bits
 * [15:8], ignored here). Fails with `error::invalid_argument` for fewer than 3 cells, an unknown type, or a number out
 * of range.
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
  case 2:
    if (number >= max_ext_spis)
      return reloco::unexpected(reloco::error::invalid_argument);
    out.intid = ext_spi_base + number;
    break;
  case 3:
    if (number >= max_ext_ppis)
      return reloco::unexpected(reloco::error::invalid_argument);
    out.intid = ext_ppi_base + number;
    break;
  default:
    return reloco::unexpected(reloco::error::invalid_argument);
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
struct dispatch_result {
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
    RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
      asm volatile("dsb ishst" ::: "memory");
    }
#else
    RELOCO_UNSAFE("a compiler barrier: it only orders memory accesses, reading and writing none") {
      asm volatile("" ::: "memory");
    }
#endif
  }
  /** @brief Makes an earlier system register write take effect. */
  static void isb() noexcept {
#if defined(__aarch64__) || defined(__arm__)
    RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
      asm volatile("isb" ::: "memory");
    }
#else
    RELOCO_UNSAFE("a compiler barrier: it only orders memory accesses, reading and writing none") {
      asm volatile("" ::: "memory");
    }
#endif
  }
  /** @brief Orders earlier memory writes (tables, commands) before a following register write that makes the GIC
   * read them. */
  static void publish() noexcept {
#if defined(__aarch64__) || defined(__arm__)
    RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
      asm volatile("dsb ishst" ::: "memory");
    }
#else
    RELOCO_UNSAFE("a compiler barrier: it only orders memory accesses, reading and writing none") {
      asm volatile("" ::: "memory");
    }
#endif
  }
  /** @brief Cleans the data cache lines holding @p bytes at @p p to the point of coherency, for a GIC that does not
   * snoop the CPU's caches (its table registers read back as Non-shareable). */
  static void clean(const void *p, std::size_t bytes) noexcept {
#if defined(__aarch64__)
    std::uint64_t ctr;
    RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
      asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    }
    const std::uintptr_t line_size = std::uintptr_t{4} << ((ctr >> 16) & 0xF);
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(p) & ~(line_size - 1);
    const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(p) + bytes;
    for (std::uintptr_t a = start; a < end; a += line_size)
      RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
        asm volatile("dc cvac, %0" ::"r"(a) : "memory");
      }
    RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
      asm volatile("dsb ish" ::: "memory");
    }
#elif defined(__arm__)
    std::uint32_t ctr;
    RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
      asm volatile("mrc p15, 0, %0, c0, c0, 1" : "=r"(ctr));
    } // CTR
    const std::uintptr_t line_size = std::uintptr_t{4} << ((ctr >> 16) & 0xF);
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(p) & ~(line_size - 1);
    const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(p) + bytes;
    for (std::uintptr_t a = start; a < end; a += line_size)
      RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
        asm volatile("mcr p15, 0, %0, c7, c10, 1" ::"r"(a) : "memory");
      } // DCCMVAC
    RELOCO_UNSAFE("a barrier, a cache-type read or a cache clean: no memory changes value") {
      asm volatile("dsb ish" ::: "memory");
    }
#else
    (void)p;
    (void)bytes;
    RELOCO_UNSAFE("a compiler barrier: it only orders memory accesses, reading and writing none") {
      asm volatile("" ::: "memory");
    }
#endif
  }
};

namespace detail {

// ============================================================================
// One frame's interrupt registers
// ============================================================================

/** Where a frame keeps each per-INTID register array. */
struct reg_offsets {
  std::uint32_t igroupr, isenabler, icenabler, ispendr, icpendr, isactiver, icactiver, ipriorityr, icfgr, igrpmodr;
};
/** The distributor's arrays for INTIDs 0..1019, also a redistributor's `SGI_base` frame (where extended PPIs follow
 * at index 32 on). */
inline constexpr reg_offsets classic_offsets{gicd::igroupr, gicd::isenabler, gicd::icenabler, gicd::ispendr,
                                             gicd::icpendr, gicd::isactiver, gicd::icactiver, gicd::ipriorityr,
                                             gicd::icfgr,   gicd::igrpmodr};
/** The distributor's arrays for the extended SPIs (index 0 = INTID 4096). */
inline constexpr reg_offsets extended_offsets{gicd::igroupr_e, gicd::isenabler_e, gicd::icenabler_e, gicd::ispendr_e,
                                              gicd::icpendr_e, gicd::isactiver_e, gicd::icactiver_e, gicd::ipriorityr_e,
                                              gicd::icfgr_e,   gicd::igrpmodr_e};

/**
 * The registers a GIC keeps per interrupt in one frame: group, enable, pending, active, priority, trigger and group
 * modifier, as arrays laid out by a `reg_offsets` and indexed by the interrupt's index in them (its INTID in the
 * classic layout). `base` is the frame's offset in the register space.
 */
class RELOCO_POINTER intid_regs {
public:
  using space = io_space_ref<device_io_space>;

  constexpr intid_regs() noexcept = default;
  constexpr intid_regs(space regs RELOCO_LIFETIMEBOUND, std::uint64_t base,
                       reg_offsets offsets = classic_offsets) noexcept
      : regs_(regs), base_(base), o_(offsets) {}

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

  /** Sets (`ISENABLER`) or clears (`ICENABLER`) the enable of interrupt @p i: write-one registers. */
  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t i, bool enabled) const noexcept {
    return write32(bit_word(enabled ? o_.isenabler : o_.icenabler, i), bit_mask(i));
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t i) const noexcept { return bit(o_.isenabler, i); }
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t i, bool pending) const noexcept {
    return write32(bit_word(pending ? o_.ispendr : o_.icpendr, i), bit_mask(i));
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t i) const noexcept { return bit(o_.ispendr, i); }
  [[nodiscard]] reloco::result<void> set_active(std::uint32_t i, bool active) const noexcept {
    return write32(bit_word(active ? o_.isactiver : o_.icactiver, i), bit_mask(i));
  }
  [[nodiscard]] reloco::result<bool> active(std::uint32_t i) const noexcept { return bit(o_.isactiver, i); }
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t i, std::uint8_t priority) const noexcept {
    return write8(o_.ipriorityr + i, priority);
  }
  [[nodiscard]] reloco::result<std::uint8_t> priority(std::uint32_t i) const noexcept {
    return read8(o_.ipriorityr + i);
  }
  /** Sets interrupt @p i edge- (true) or level-triggered (false). The caller leaves SGIs alone (always edge). */
  [[nodiscard]] reloco::result<void> set_edge(std::uint32_t i, bool edge) const noexcept {
    const std::uint32_t b = 2u << pair_shift(i);
    return modify32(pair_word(o_.icfgr, i), b, edge ? b : 0);
  }
  [[nodiscard]] reloco::result<bool> edge(std::uint32_t i) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, read32(pair_word(o_.icfgr, i)));
    return (v & (2u << pair_shift(i))) != 0;
  }
  /** `IGROUPR` bit (1 = Group 1) and, when @p with_modifier, `IGRPMODR` bit (with Group 1: 1 = Secure Group 1). */
  [[nodiscard]] reloco::result<void> set_group(std::uint32_t i, bool group1, bool modifier,
                                               bool with_modifier) const noexcept {
    const std::uint32_t m = bit_mask(i);
    RELOCO_RETURN_IF_ERROR(modify32(bit_word(o_.igroupr, i), m, group1 ? m : 0));
    if (with_modifier)
      return modify32(bit_word(o_.igrpmodr, i), m, modifier ? m : 0);
    return {};
  }
  [[nodiscard]] reloco::result<hw::irq_security_domain> group(std::uint32_t i, bool with_modifier) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const bool g1, bit(o_.igroupr, i));
    if (!g1)
      return group0;
    if (with_modifier) {
      RELOCO_ASSIGN_OR_RETURN(const bool mod, bit(o_.igrpmodr, i));
      if (mod)
        return group1_secure;
    }
    return group1_non_secure;
  }

  /** Disables, clears and gives defaults to the 32 interrupts of word @p word: group (all Group 1 or all Group 0),
   * priority, level trigger. @p has_sgis: word 0 of the classic layout, whose SGI half of `ICFGR` is read-only. */
  [[nodiscard]] reloco::result<void> reset_word(std::uint32_t word, bool group1, bool clear_modifier,
                                                std::uint8_t priority, bool has_sgis = false) const noexcept {
    RELOCO_RETURN_IF_ERROR(write32(o_.icenabler + word * 4, 0xFFFFFFFFu));
    RELOCO_RETURN_IF_ERROR(write32(o_.icpendr + word * 4, 0xFFFFFFFFu));
    RELOCO_RETURN_IF_ERROR(write32(o_.icactiver + word * 4, 0xFFFFFFFFu));
    RELOCO_RETURN_IF_ERROR(write32(o_.igroupr + word * 4, group1 ? 0xFFFFFFFFu : 0u));
    if (clear_modifier)
      RELOCO_RETURN_IF_ERROR(write32(o_.igrpmodr + word * 4, 0));
    const std::uint32_t prio4 = 0x01010101u * priority;
    for (std::uint32_t i = 0; i < 8; ++i)
      RELOCO_RETURN_IF_ERROR(write32(o_.ipriorityr + word * 32 + i * 4, prio4));
    // Level trigger; PPI trigger bits are often fixed, written anyway (ignored where read-only).
    if (!has_sgis)
      RELOCO_RETURN_IF_ERROR(write32(o_.icfgr + word * 8, 0));
    return write32(o_.icfgr + word * 8 + 4, 0);
  }

private:
  [[nodiscard]] reloco::result<bool> bit(std::uint32_t array, std::uint32_t i) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, read32(bit_word(array, i)));
    return (v & bit_mask(i)) != 0;
  }

  space regs_{};
  std::uint64_t base_ = 0;
  reg_offsets o_ = classic_offsets;
};

// ============================================================================
// The line table behind irqc_ref
// ============================================================================

/**
 * How INTIDs map to slots of the caller's `gic::line` array: INTIDs `0 .. lines - 1` first, then the extended PPIs
 * the redistributors implement, then the extended SPIs the distributor implements. LPIs live in their own array.
 */
struct intid_map {
  std::uint32_t lines = 0;    ///< SGIs, PPIs and SPIs: INTIDs 0 .. lines - 1.
  std::uint32_t ext_ppis = 0; ///< INTIDs 1056 .. 1056 + ext_ppis - 1.
  std::uint32_t ext_spis = 0; ///< INTIDs 4096 .. 4096 + ext_spis - 1.

  [[nodiscard]] constexpr std::uint32_t slots() const noexcept { return lines + ext_ppis + ext_spis; }
  /** The slot of @p intid, or `error::not_found` when the GIC does not implement it (LPIs included). */
  [[nodiscard]] reloco::result<std::uint32_t> slot_of(std::uint32_t intid) const noexcept {
    if (intid < lines)
      return intid;
    if (intid >= ext_ppi_base && intid - ext_ppi_base < ext_ppis)
      return lines + (intid - ext_ppi_base);
    if (intid >= ext_spi_base && intid - ext_spi_base < ext_spis)
      return lines + ext_ppis + (intid - ext_spi_base);
    return reloco::unexpected(reloco::error::not_found);
  }
  [[nodiscard]] constexpr std::uint32_t intid_of(std::uint32_t slot) const noexcept {
    if (slot < lines)
      return slot;
    if (slot < lines + ext_ppis)
      return ext_ppi_base + (slot - lines);
    return ext_spi_base + (slot - lines - ext_ppis);
  }
};

/** The caller's `gic::line` arrays, filled with one `irq_source` per INTID slot (and per LPI). */
class RELOCO_POINTER line_table {
public:
  line_table() noexcept = default;
  line_table(const line_table &) = delete;
  line_table &operator=(const line_table &) = delete;

  /** Constructs a fresh source, numbered with its INTID, in every slot of @p storage (past `map.slots()` too: those
   * stay unused). */
  void bind(reloco::span<line> storage RELOCO_LIFETIME_CAPTURE_BY_THIS, intid_map map) noexcept {
    lines_ = storage;
    map_ = map;
    for (std::uint32_t slot = 0; slot < lines_.size(); ++slot)
      place(lines_[slot], map_.intid_of(slot));
  }
  /** The LPIs' sources: `storage[i]` stands for INTID 8192 + i. */
  void bind_lpis(reloco::span<line> storage RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    lpis_ = storage;
    for (std::uint32_t i = 0; i < lpis_.size(); ++i)
      place(lpis_[i], lpi_base + i);
  }

  [[nodiscard]] const intid_map &map() const & noexcept RELOCO_LIFETIMEBOUND { return map_; }
  const intid_map &map() const && = delete;
  /** Sources with an INTID the GIC implements. */
  [[nodiscard]] std::uint32_t sources() const noexcept {
    return lines_.size() < map_.slots() ? static_cast<std::uint32_t>(lines_.size()) : map_.slots();
  }
  [[nodiscard]] std::uint32_t lpis() const noexcept { return static_cast<std::uint32_t>(lpis_.size()); }

  /** The source for @p intid, or `error::not_found` when it has none. */
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>>
  try_get(std::uint32_t intid) const & noexcept RELOCO_LIFETIMEBOUND {
    const reloco::optional<const hw::irq_source &> src = find(intid);
    if (!src)
      return reloco::unexpected(reloco::error::not_found);
    return std::ref(*src);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> try_get(std::uint32_t) const && = delete;

  /** Calls the handler of @p intid; false if it has none or no source. */
  bool dispatch(std::uint32_t intid) const noexcept {
    const reloco::optional<const hw::irq_source &> src = find(intid);
    if (!src || !src->has_handler())
      return false;
    src->dispatch();
    return true;
  }

private:
  static void place(line &l, std::uint32_t intid) noexcept {
    l.reset();
    (void)l.emplace(intid);
  }
  // The source in @p intid's line, if it has one.
  [[nodiscard]] reloco::optional<const hw::irq_source &> find(std::uint32_t intid) const noexcept RELOCO_LIFETIMEBOUND {
    if (is_lpi(intid)) {
      const std::uint32_t i = intid - lpi_base;
      return i < lpis_.size() ? source_in(lpis_[i]) : reloco::optional<const hw::irq_source &>{};
    }
    const auto slot = map_.slot_of(intid);
    if (!slot || *slot >= lines_.size())
      return {};
    return source_in(lines_[*slot]);
  }
  [[nodiscard]] static reloco::optional<const hw::irq_source &> source_in(const line &l RELOCO_LIFETIMEBOUND) noexcept {
    if (!l)
      return {};
    return *l;
  }

  reloco::span<line> lines_{};
  reloco::span<line> lpis_{};
  intid_map map_{};
};

/** A bounds-checked cursor over caller storage holding a saved context (suspend/resume, hotplug):
 * `error::capacity_exceeded` past its end. */
template <typename Word> class RELOCO_POINTER context_cursor {
public:
  explicit context_cursor(reloco::span<Word> words RELOCO_LIFETIMEBOUND) noexcept : words_(words) {}

  [[nodiscard]] reloco::result<void> put(std::uint32_t value) noexcept {
    if (at_ >= words_.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    words_[at_++] = value;
    return {};
  }
  [[nodiscard]] reloco::result<std::uint32_t> get() noexcept {
    if (at_ >= words_.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    return static_cast<std::uint32_t>(words_[at_++]);
  }

private:
  reloco::span<Word> words_;
  std::size_t at_ = 0;
};

/** Saves (@p save true) or restores one word's worth (32 interrupts, word @p w of the frame's arrays) of the
 * registers a context keeps: group, group modifier (if @p modifier), enable, active, priorities, triggers. Enables
 * are restored last, by `ICENABLER`/`ISENABLER`. */
struct word_context {
  static constexpr std::size_t words(bool modifier) noexcept { return (modifier ? 4 : 3) + 8 + 2; }

  static reloco::result<void> save(const intid_regs &r, const reg_offsets &o, std::uint32_t w, bool modifier,
                                   context_cursor<std::uint32_t> &c) noexcept {
    RELOCO_RETURN_IF_ERROR(copy_out(r, o.igroupr + w * 4, c));
    if (modifier)
      RELOCO_RETURN_IF_ERROR(copy_out(r, o.igrpmodr + w * 4, c));
    RELOCO_RETURN_IF_ERROR(copy_out(r, o.isenabler + w * 4, c));
    RELOCO_RETURN_IF_ERROR(copy_out(r, o.isactiver + w * 4, c));
    for (std::uint32_t i = 0; i < 8; ++i)
      RELOCO_RETURN_IF_ERROR(copy_out(r, o.ipriorityr + w * 32 + i * 4, c));
    RELOCO_RETURN_IF_ERROR(copy_out(r, o.icfgr + w * 8, c));
    return copy_out(r, o.icfgr + w * 8 + 4, c);
  }
  static reloco::result<void> restore(const intid_regs &r, const reg_offsets &o, std::uint32_t w, bool modifier,
                                      bool has_sgis, context_cursor<const std::uint32_t> &c) noexcept {
    RELOCO_RETURN_IF_ERROR(r.write32(o.icenabler + w * 4, 0xFFFFFFFFu));
    RELOCO_RETURN_IF_ERROR(copy_in(r, o.igroupr + w * 4, c));
    if (modifier)
      RELOCO_RETURN_IF_ERROR(copy_in(r, o.igrpmodr + w * 4, c));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t enables, c.get());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t active, c.get());
    RELOCO_RETURN_IF_ERROR(r.write32(o.icactiver + w * 4, ~active));
    RELOCO_RETURN_IF_ERROR(r.write32(o.isactiver + w * 4, active));
    for (std::uint32_t i = 0; i < 8; ++i)
      RELOCO_RETURN_IF_ERROR(copy_in(r, o.ipriorityr + w * 32 + i * 4, c));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t cfg0, c.get());
    if (!has_sgis) // The SGIs' trigger word is read-only.
      RELOCO_RETURN_IF_ERROR(r.write32(o.icfgr + w * 8, cfg0));
    RELOCO_RETURN_IF_ERROR(copy_in(r, o.icfgr + w * 8 + 4, c));
    return r.write32(o.isenabler + w * 4, enables);
  }

private:
  static reloco::result<void> copy_out(const intid_regs &r, std::uint32_t offset,
                                       context_cursor<std::uint32_t> &c) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, r.read32(offset));
    return c.put(v);
  }
  static reloco::result<void> copy_in(const intid_regs &r, std::uint32_t offset,
                                      context_cursor<const std::uint32_t> &c) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, c.get());
    return r.write32(offset, v);
  }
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
 * `irqc_traits` for a GIC driver, written once against the members both drivers provide: `source`, `msi_source`,
 * `set_enabled`, `set_trigger`, `claim`, `routable`, `route_to_current`, `set_target`, `set_group`,
 * `default_priority`, `set_priority`, `send_sgi`, `mask_for_thread`, `complete_deferred` and `capabilities`.
 */
template <typename Driver> struct irqc_glue {
  static reloco::result<void> enable_intr(Driver &d, const hw::irq_source &src) noexcept {
    RELOCO_RETURN_IF_ERROR(d.set_enabled(src.irq(), true));
    src.set_enabled(true);
    return {};
  }
  static reloco::result<void> disable_intr(Driver &d, const hw::irq_source &src) noexcept {
    RELOCO_RETURN_IF_ERROR(d.set_enabled(src.irq(), false));
    src.set_enabled(false);
    return {};
  }
  /** Disables the source, sets its trigger, claims it for the driver's world (group and priority), routes an
   * SPI to the calling CPU, registers the handler and enables it. */
  static reloco::result<void>
  setup_intr(Driver &d, const hw::irq_source &src, hw::irq_config cfg,
             reloco::function_ref<void(const hw::irq_source &)> handler RELOCO_LIFETIME_CAPTURE_BY(src)) noexcept {
    const std::uint32_t intid = src.irq();
    RELOCO_RETURN_IF_ERROR(disable_intr(d, src));
    RELOCO_RETURN_IF_ERROR(d.set_trigger(intid, cfg));
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_security_domain domain, d.claim(intid));
    src.set_security_domain(domain);
    if (d.routable(intid))
      RELOCO_RETURN_IF_ERROR(d.route_to_current(intid));
    src.set_config(cfg);
    src.set_handler(handler);
    return enable_intr(d, src);
  }
  static reloco::result<void> teardown_intr(Driver &d, const hw::irq_source &src) noexcept {
    RELOCO_RETURN_IF_ERROR(disable_intr(d, src));
    src.clear_handler();
    return {};
  }
  /** Resolves a devicetree specifier (recording its trigger in the source), a flat INTID (`gsi`), or an MSI vector
   * (`msi`: the driver's `msi_source`, e.g. the GICv3's LPI of that index). */
  static reloco::result<std::reference_wrapper<const hw::irq_source>> map_intr(Driver &d,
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
      return d.msi_source(data.msi_vector);
    }
    RELOCO_ASSIGN_OR_RETURN(const std::reference_wrapper<const hw::irq_source> src, d.source(intid));
    if (has_trigger)
      src.get().set_config(trigger);
    return src;
  }
  static reloco::result<void> assign_cpu(Driver &d, const hw::irq_source &src, std::size_t cpu) noexcept {
    RELOCO_RETURN_IF_ERROR(d.set_target(src.irq(), cpu));
    src.set_target_cpu(cpu);
    return {};
  }
  /** Moves the source to another group, with that group's default priority. */
  static reloco::result<void> assign_security_domain(Driver &d, const hw::irq_source &src,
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
  /** Before the source's work is handed to a thread by a caller's own dispatch loop: masks it (EOImode 0), or
   * nothing (EOImode 1: it stays active until `post_ithread`). */
  static reloco::result<void> pre_ithread(Driver &d, const hw::irq_source &src) noexcept {
    return d.mask_for_thread(src.irq());
  }
  /** The thread is done: unmasks the source (unless it was disabled meanwhile) or deactivates it. */
  static reloco::result<void> post_ithread(Driver &d, const hw::irq_source &src) noexcept {
    return d.complete_deferred(src.irq(), src.is_enabled());
  }
  /** Nothing: `dispatch()` ends every interrupt it acknowledges. */
  static reloco::result<void> post_filter(Driver &, const hw::irq_source &) noexcept { return {}; }
  static reloco::result<hw::irqc_capabilities> capabilities(Driver &d) noexcept { return d.capabilities(); }
};

} // namespace detail

} // namespace structo::arch::arm::gic
