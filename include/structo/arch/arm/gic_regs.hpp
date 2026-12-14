// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gic_regs.hpp
 * @brief Register maps of the Arm Generic Interrupt Controller, versions 2 and 3: the distributor (`GICD_*`, both
 * versions, with the GICv3.1 extended SPI range), the GICv2 memory-mapped CPU interface (`GICC_*`, also the layout of
 * the virtual CPU interface `GICV_*`), the GICv2 hypervisor interface (`GICH_*`), the GICv3 redistributor (`GICR_*`,
 * with LPIs), the ITS (`GITS_*` and its commands), and the bits of the GICv3 CPU (`ICC_*`) and hypervisor (`ICH_*`)
 * system registers. Shared by the drivers (`gicv2.hpp`, `gicv3.hpp`, `gicv3_its.hpp`, `gicv2_hyp.hpp`,
 * `gicv3_hyp.hpp`) and any model of the same layout. Offsets are bytes from the start of each
 * frame; bit names follow the GIC architecture specification (Arm IHI 0048B for GICv2, Arm IHI 0069 for GICv3).
 *
 * Several registers have two layouts, one seen by Secure accesses and one by Non-secure accesses (when the GIC
 * implements two Security states), or a third when GICv3's `GICD_CTLR.DS` is set. Such bits are grouped by view
 * below (`ctlr_s_*`, `ctlr_ns_*`, `ctlr_ds_*`).
 */

#include <cstdint>

namespace structo::arch::arm::gic {

/** @brief INTID ranges. */
inline constexpr std::uint32_t sgi_base = 0;  ///< Software Generated Interrupts: 0..15, banked per CPU.
inline constexpr std::uint32_t ppi_base = 16; ///< Private Peripheral Interrupts: 16..31, banked per CPU.
inline constexpr std::uint32_t spi_base = 32; ///< Shared Peripheral Interrupts: 32..1019.
inline constexpr std::uint32_t sgi_count = 16;
inline constexpr std::uint32_t private_count = 32; ///< SGIs and PPIs.
inline constexpr std::uint32_t max_spi_intid = 1019;
inline constexpr std::uint32_t max_intids = 1020;   ///< INTIDs 0..1019: SGIs, PPIs and SPIs.
inline constexpr std::uint32_t ext_ppi_base = 1056; ///< GICv3.1 extended PPIs: 1056..1119, banked per CPU.
inline constexpr std::uint32_t max_ext_ppis = 64;
inline constexpr std::uint32_t ext_spi_base = 4096; ///< GICv3.1 extended SPIs: 4096..5119.
inline constexpr std::uint32_t max_ext_spis = 1024;
inline constexpr std::uint32_t lpi_base = 8192;       ///< GICv3 Locality-specific Peripheral Interrupts: 8192 and up.
inline constexpr std::uint32_t min_lpi_id_bits = 14;  ///< The fewest INTID bits a GIC with LPIs supports.
inline constexpr std::uint32_t spurious_g1s = 1020;   ///< GICv3, EL3 only: a Secure Group 1 interrupt is pending.
inline constexpr std::uint32_t spurious_g1ns = 1021;  ///< GICv3, EL3 only: a Non-secure Group 1 interrupt is pending.
inline constexpr std::uint32_t spurious_other = 1022; ///< GICv2: the pending interrupt is of the other group.
inline constexpr std::uint32_t spurious = 1023;       ///< Nothing to acknowledge.

/** @brief Whether @p intid is a real interrupt rather than one of the special values 1020..1023. */
[[nodiscard]] constexpr bool is_special_intid(std::uint32_t intid) noexcept { return intid >= 1020 && intid <= 1023; }
/** @brief Whether @p intid is an extended PPI (GICv3.1). */
[[nodiscard]] constexpr bool is_ext_ppi(std::uint32_t intid) noexcept {
  return intid >= ext_ppi_base && intid < ext_ppi_base + max_ext_ppis;
}
/** @brief Whether @p intid is an extended SPI (GICv3.1). */
[[nodiscard]] constexpr bool is_ext_spi(std::uint32_t intid) noexcept {
  return intid >= ext_spi_base && intid < ext_spi_base + max_ext_spis;
}
/** @brief Whether @p intid is an LPI. */
[[nodiscard]] constexpr bool is_lpi(std::uint32_t intid) noexcept { return intid >= lpi_base; }

/** @brief Offset of the 32-bit word holding @p intid in a one-bit-per-INTID register array at @p base. */
[[nodiscard]] constexpr std::uint32_t bit_word(std::uint32_t base, std::uint32_t intid) noexcept {
  return base + (intid / 32) * 4;
}
/** @brief The bit of @p intid in its word of a one-bit-per-INTID register array. */
[[nodiscard]] constexpr std::uint32_t bit_mask(std::uint32_t intid) noexcept { return 1u << (intid % 32); }
/** @brief Offset of the 32-bit word holding @p intid in a two-bits-per-INTID array (`ICFGR`, `NSACR`). */
[[nodiscard]] constexpr std::uint32_t pair_word(std::uint32_t base, std::uint32_t intid) noexcept {
  return base + (intid / 16) * 4;
}
/** @brief The shift of @p intid's field in its word of a two-bits-per-INTID array. */
[[nodiscard]] constexpr std::uint32_t pair_shift(std::uint32_t intid) noexcept { return (intid % 16) * 2; }

// ============================================================================
// Distributor (GICD), GICv2 and GICv3
// ============================================================================

namespace gicd {

inline constexpr std::uint32_t ctlr = 0x0000;
inline constexpr std::uint32_t typer = 0x0004;
inline constexpr std::uint32_t iidr = 0x0008;
inline constexpr std::uint32_t typer2 = 0x000C;  ///< GICv3.1+.
inline constexpr std::uint32_t statusr = 0x0010; ///< GICv3.
inline constexpr std::uint32_t igroupr = 0x0080;
inline constexpr std::uint32_t isenabler = 0x0100;
inline constexpr std::uint32_t icenabler = 0x0180;
inline constexpr std::uint32_t ispendr = 0x0200;
inline constexpr std::uint32_t icpendr = 0x0280;
inline constexpr std::uint32_t isactiver = 0x0300;
inline constexpr std::uint32_t icactiver = 0x0380;
inline constexpr std::uint32_t ipriorityr = 0x0400; ///< One byte per INTID.
inline constexpr std::uint32_t itargetsr = 0x0800;  ///< GICv2 (and GICv3 without affinity routing): one byte per INTID.
inline constexpr std::uint32_t icfgr = 0x0C00;      ///< Two bits per INTID; bit 1 of each pair: 1 = edge.
inline constexpr std::uint32_t igrpmodr = 0x0D00;   ///< GICv3: with IGROUPR, selects Secure Group 1.
inline constexpr std::uint32_t nsacr = 0x0E00;
inline constexpr std::uint32_t sgir = 0x0F00;      ///< GICv2.
inline constexpr std::uint32_t cpendsgir = 0x0F10; ///< GICv2.
inline constexpr std::uint32_t spendsgir = 0x0F20; ///< GICv2.
inline constexpr std::uint32_t irouter = 0x6000;   ///< GICv3: 64 bits per INTID, from INTID 32 (offset 0x6100).
// GICv3.1 extended SPI range: the same registers, indexed from INTID 4096 (`GICD_<name><n>E`).
inline constexpr std::uint32_t igroupr_e = 0x1000;
inline constexpr std::uint32_t isenabler_e = 0x1200;
inline constexpr std::uint32_t icenabler_e = 0x1400;
inline constexpr std::uint32_t ispendr_e = 0x1600;
inline constexpr std::uint32_t icpendr_e = 0x1800;
inline constexpr std::uint32_t isactiver_e = 0x1A00;
inline constexpr std::uint32_t icactiver_e = 0x1C00;
inline constexpr std::uint32_t ipriorityr_e = 0x2000;
inline constexpr std::uint32_t icfgr_e = 0x3000;
inline constexpr std::uint32_t igrpmodr_e = 0x3400;
inline constexpr std::uint32_t nsacr_e = 0x3600;
inline constexpr std::uint32_t irouter_e = 0x8000;
inline constexpr std::uint32_t pidr2_v2 = 0x0FE8; ///< GICv2 `ICPIDR2`: ArchRev in bits [7:4].
inline constexpr std::uint32_t pidr2_v3 = 0xFFE8; ///< GICv3 `GICD_PIDR2`: ArchRev in bits [7:4].

/** @brief Offset of `GICD_IROUTER<intid>` (GICv3). */
[[nodiscard]] constexpr std::uint32_t irouter_of(std::uint32_t intid) noexcept { return irouter + intid * 8; }
/** @brief Offset of `GICD_IROUTER<n>E` for extended SPI @p intid (GICv3.1). */
[[nodiscard]] constexpr std::uint32_t irouter_e_of(std::uint32_t intid) noexcept {
  return irouter_e + (intid - ext_spi_base) * 8;
}

// GICD_CTLR, GICv2 Secure view (and the only view without the Security Extensions).
inline constexpr std::uint32_t ctlr_v2_enable_grp0 = 1u << 0;
inline constexpr std::uint32_t ctlr_v2_enable_grp1 = 1u << 1;
// GICD_CTLR, GICv2 Non-secure view.
inline constexpr std::uint32_t ctlr_v2_ns_enable = 1u << 0; ///< Enables Group 1.

// GICD_CTLR, GICv3 Secure view with DS == 0.
inline constexpr std::uint32_t ctlr_s_enable_grp0 = 1u << 0;
inline constexpr std::uint32_t ctlr_s_enable_grp1ns = 1u << 1;
inline constexpr std::uint32_t ctlr_s_enable_grp1s = 1u << 2;
inline constexpr std::uint32_t ctlr_s_are_s = 1u << 4;
inline constexpr std::uint32_t ctlr_s_are_ns = 1u << 5;
inline constexpr std::uint32_t ctlr_s_ds = 1u << 6;
// GICD_CTLR, GICv3 Non-secure view with DS == 0.
inline constexpr std::uint32_t ctlr_ns_enable_grp1 = 1u << 0;  ///< Not used with affinity routing.
inline constexpr std::uint32_t ctlr_ns_enable_grp1a = 1u << 1; ///< Enables Non-secure Group 1, affinity routed.
inline constexpr std::uint32_t ctlr_ns_are_ns = 1u << 4;
// GICD_CTLR, GICv3 with DS == 1 (a single Security state).
inline constexpr std::uint32_t ctlr_ds_enable_grp0 = 1u << 0;
inline constexpr std::uint32_t ctlr_ds_enable_grp1 = 1u << 1;
inline constexpr std::uint32_t ctlr_ds_are = 1u << 4;
inline constexpr std::uint32_t ctlr_ds_ds = 1u << 6;
// GICD_CTLR, GICv3, every view.
inline constexpr std::uint32_t ctlr_rwp = 1u << 31; ///< Register write pending.

// GICD_TYPER.
inline constexpr std::uint32_t typer_it_lines_mask = 0x1F; ///< Lines = 32 * (ITLinesNumber + 1).
inline constexpr std::uint32_t typer_cpu_number_shift = 5; ///< GICv2: CPUs = CPUNumber + 1.
inline constexpr std::uint32_t typer_cpu_number_mask = 0x7;
inline constexpr std::uint32_t typer_security_extn = 1u << 10; ///< Two Security states (RAZ when GICv3's DS == 1).
inline constexpr std::uint32_t typer_espi = 1u << 8;           ///< GICv3.1: the extended SPI range exists.
inline constexpr std::uint32_t typer_mbis = 1u << 16;          ///< GICv3: message-based SPIs.
inline constexpr std::uint32_t typer_lpis = 1u << 17;          ///< GICv3: LPIs are supported.
inline constexpr std::uint32_t typer_dvis = 1u << 18;          ///< GICv4: direct virtual LPI injection.
inline constexpr std::uint32_t typer_id_bits_shift = 19;       ///< GICv3: INTID bits - 1.
inline constexpr std::uint32_t typer_espi_range_shift = 27;    ///< GICv3.1: extended SPIs = 32 * (ESPI_range + 1).

/** @brief Number of INTIDs below 1020 the distributor implements, from `GICD_TYPER`. */
[[nodiscard]] constexpr std::uint32_t lines_from_typer(std::uint32_t typer_value) noexcept {
  const std::uint32_t lines = 32 * ((typer_value & typer_it_lines_mask) + 1);
  return lines > max_intids ? max_intids : lines;
}

/** @brief Extended SPIs the distributor implements (GICv3.1), from `GICD_TYPER`. */
[[nodiscard]] constexpr std::uint32_t ext_spis_from_typer(std::uint32_t typer_value) noexcept {
  return (typer_value & typer_espi) != 0 ? 32 * (((typer_value >> typer_espi_range_shift) & 0x1F) + 1) : 0;
}
/** @brief INTID bits the GIC implements (GICv3), from `GICD_TYPER`. */
[[nodiscard]] constexpr std::uint32_t id_bits_from_typer(std::uint32_t typer_value) noexcept {
  return ((typer_value >> typer_id_bits_shift) & 0x1F) + 1;
}

// GICD_SGIR (GICv2).
inline constexpr std::uint32_t sgir_filter_list = 0u << 24;   ///< Send to the CPUs in CPUTargetList.
inline constexpr std::uint32_t sgir_filter_others = 1u << 24; ///< Send to every CPU but the requester.
inline constexpr std::uint32_t sgir_filter_self = 2u << 24;   ///< Send to the requester only.
inline constexpr std::uint32_t sgir_targets_shift = 16;
inline constexpr std::uint32_t sgir_nsatt = 1u << 15; ///< Secure writes only: send only if the SGI is Group 1.
inline constexpr std::uint32_t sgir_intid_mask = 0xF;

// GICD_IROUTER (GICv3).
inline constexpr std::uint64_t irouter_irm = std::uint64_t{1} << 31; ///< Any participating CPU.

/** @brief The `GICD_IROUTER`/`ICC_SGI*R` affinity fields (Aff3.Aff2.Aff1.Aff0) of an `MPIDR` value. */
[[nodiscard]] constexpr std::uint64_t affinity_of_mpidr(std::uint64_t mpidr) noexcept {
  return mpidr & 0xFF00FFFFFFull;
}

// ICPIDR2 / GICD_PIDR2.
[[nodiscard]] constexpr std::uint32_t arch_rev(std::uint32_t pidr2) noexcept { return (pidr2 >> 4) & 0xF; }

} // namespace gicd

// ============================================================================
// Memory-mapped CPU interface (GICC), GICv2
// ============================================================================

namespace gicc {

inline constexpr std::uint32_t ctlr = 0x0000;
inline constexpr std::uint32_t pmr = 0x0004;
inline constexpr std::uint32_t bpr = 0x0008;
inline constexpr std::uint32_t iar = 0x000C;
inline constexpr std::uint32_t eoir = 0x0010;
inline constexpr std::uint32_t rpr = 0x0014;
inline constexpr std::uint32_t hppir = 0x0018;
inline constexpr std::uint32_t abpr = 0x001C;
inline constexpr std::uint32_t aiar = 0x0020;  ///< Secure access to the Non-secure (Group 1) `IAR`.
inline constexpr std::uint32_t aeoir = 0x0024; ///< Secure access to the Non-secure (Group 1) `EOIR`.
inline constexpr std::uint32_t ahppir = 0x0028;
inline constexpr std::uint32_t apr0 = 0x00D0;
inline constexpr std::uint32_t nsapr0 = 0x00E0;
inline constexpr std::uint32_t iidr = 0x00FC;
inline constexpr std::uint32_t dir = 0x1000;

// GICC_CTLR, Secure view (and the only view without the Security Extensions).
inline constexpr std::uint32_t ctlr_s_enable_grp0 = 1u << 0;
inline constexpr std::uint32_t ctlr_s_enable_grp1 = 1u << 1;
inline constexpr std::uint32_t ctlr_s_ack_ctl = 1u << 2; ///< Deprecated: Secure IAR may acknowledge Group 1.
inline constexpr std::uint32_t ctlr_s_fiq_en = 1u << 3;  ///< Signal Group 0 as FIQ.
inline constexpr std::uint32_t ctlr_s_cbpr = 1u << 4;
inline constexpr std::uint32_t ctlr_s_fiq_byp_dis_grp0 = 1u << 5;
inline constexpr std::uint32_t ctlr_s_irq_byp_dis_grp0 = 1u << 6;
inline constexpr std::uint32_t ctlr_s_fiq_byp_dis_grp1 = 1u << 7;
inline constexpr std::uint32_t ctlr_s_irq_byp_dis_grp1 = 1u << 8;
inline constexpr std::uint32_t ctlr_s_eoimode_s = 1u << 9;
inline constexpr std::uint32_t ctlr_s_eoimode_ns = 1u << 10;
// GICC_CTLR, Non-secure view.
inline constexpr std::uint32_t ctlr_ns_enable_grp1 = 1u << 0;
inline constexpr std::uint32_t ctlr_ns_fiq_byp_dis_grp1 = 1u << 5;
inline constexpr std::uint32_t ctlr_ns_irq_byp_dis_grp1 = 1u << 6;
inline constexpr std::uint32_t ctlr_ns_eoimode_ns = 1u << 9;

// GICC_IAR.
inline constexpr std::uint32_t iar_intid_mask = 0x3FF;
inline constexpr std::uint32_t iar_cpuid_shift = 10; ///< SGIs: the requesting CPU interface.
inline constexpr std::uint32_t iar_cpuid_mask = 0x7;

} // namespace gicc

// ============================================================================
// Redistributor (GICR), GICv3
// ============================================================================

namespace gicr {

inline constexpr std::uint32_t frame_size = 0x10000;       ///< 64 KiB per frame.
inline constexpr std::uint32_t sgi_frame = frame_size;     ///< `SGI_base`: the second frame.
inline constexpr std::uint32_t stride_v3 = 2 * frame_size; ///< `RD_base` + `SGI_base`.
inline constexpr std::uint32_t stride_v4 = 4 * frame_size; ///< Plus `VLPI_base` and a reserved frame (`TYPER.VLPIS`).

// RD_base frame.
inline constexpr std::uint32_t ctlr = 0x0000;
inline constexpr std::uint32_t iidr = 0x0004;
inline constexpr std::uint32_t typer = 0x0008; ///< 64 bits.
inline constexpr std::uint32_t statusr = 0x0010;
inline constexpr std::uint32_t waker = 0x0014;
inline constexpr std::uint32_t pidr2 = 0xFFE8;

inline constexpr std::uint32_t setlpir = 0x0040;   ///< 64 bits: make an LPI pending (with `TYPER.DirectLPI`).
inline constexpr std::uint32_t clrlpir = 0x0048;   ///< 64 bits: make an LPI not pending.
inline constexpr std::uint32_t propbaser = 0x0070; ///< 64 bits: the LPI configuration (property) table.
inline constexpr std::uint32_t pendbaser = 0x0078; ///< 64 bits: this redistributor's LPI pending table.
inline constexpr std::uint32_t invlpir = 0x00A0;   ///< 64 bits: reread one LPI's configuration.
inline constexpr std::uint32_t invallr = 0x00B0;   ///< 64 bits: reread every LPI's configuration.
inline constexpr std::uint32_t syncr = 0x00C0;     ///< Bit 0: a write to the registers above is in progress.

inline constexpr std::uint32_t ctlr_enable_lpis = 1u << 0;
inline constexpr std::uint32_t ctlr_rwp = 1u << 3;
inline constexpr std::uint64_t typer_plpis = 1u << 0; ///< Physical LPIs supported.
inline constexpr std::uint64_t typer_vlpis = 1u << 1;
inline constexpr std::uint64_t typer_direct_lpi = 1u << 3; ///< `SETLPIR`, `CLRLPIR`, `INVLPIR`, `INVALLR`, `SYNCR`.
inline constexpr std::uint64_t typer_last = 1u << 4;
inline constexpr std::uint32_t typer_processor_number_shift =
    8;                                                  ///< 16 bits: the ITS's target when `GITS_TYPER.PTA` is 0.
inline constexpr std::uint32_t typer_ppinum_shift = 27; ///< GICv3.1: 0 = no extended PPIs, 1 = 32, 2 = 64.
inline constexpr std::uint32_t syncr_busy = 1u << 0;

// GICR_PROPBASER, GICR_PENDBASER, and the GITS_BASER/CBASER attribute fields of the same names.
inline constexpr std::uint32_t baser_inner_cache_shift = 7;
inline constexpr std::uint32_t baser_shareability_shift = 10;
inline constexpr std::uint32_t baser_outer_cache_shift = 56;
inline constexpr std::uint64_t baser_shareability_mask = std::uint64_t{3} << baser_shareability_shift;
inline constexpr std::uint64_t baser_address_mask = 0x000F'FFFF'FFFF'F000ull;     ///< PA[51:12].
inline constexpr std::uint64_t pendbaser_address_mask = 0x000F'FFFF'FFFF'0000ull; ///< PA[51:16].
inline constexpr std::uint64_t pendbaser_ptz = std::uint64_t{1} << 62;            ///< The pending table is all zeros.
inline constexpr std::uint64_t propbaser_id_bits_mask = 0x1F;                     ///< INTID bits - 1 the table covers.
// Cacheability values (InnerCache, OuterCache) and Shareability values.
inline constexpr std::uint64_t cache_device = 0; ///< Device-nGnRnE (OuterCache: same as inner).
inline constexpr std::uint64_t cache_non_cacheable = 1;
inline constexpr std::uint64_t cache_write_back = 7; ///< Normal, read- and write-allocate, write-back.
inline constexpr std::uint64_t non_shareable = 0;
inline constexpr std::uint64_t inner_shareable = 1;

/** @brief Extended PPIs a redistributor implements (GICv3.1), from `GICR_TYPER`. */
[[nodiscard]] constexpr std::uint32_t ext_ppis_from_typer(std::uint64_t typer_value) noexcept {
  const std::uint64_t ppinum = (typer_value >> typer_ppinum_shift) & 0x1F;
  return ppinum == 1 ? 32 : ppinum == 2 ? 64 : 0;
}
/** @brief The redistributor's processor number (`GICR_TYPER.Processor_Number`). */
[[nodiscard]] constexpr std::uint32_t processor_number_of_typer(std::uint64_t typer_value) noexcept {
  return static_cast<std::uint32_t>((typer_value >> typer_processor_number_shift) & 0xFFFF);
}
inline constexpr std::uint32_t typer_affinity_shift = 32; ///< Aff3.Aff2.Aff1.Aff0 in bits [63:32].
inline constexpr std::uint32_t waker_processor_sleep = 1u << 1;
inline constexpr std::uint32_t waker_children_asleep = 1u << 2;

/** @brief The `MPIDR`-layout affinity (Aff3 in [39:32], Aff2.Aff1.Aff0 in [23:0]) a `GICR_TYPER` reports. */
[[nodiscard]] constexpr std::uint64_t mpidr_affinity_of_typer(std::uint64_t typer_value) noexcept {
  const std::uint64_t aff = typer_value >> typer_affinity_shift; // Aff3 in [31:24], Aff2.Aff1.Aff0 in [23:0].
  return ((aff & 0xFF000000ull) << 8) | (aff & 0x00FFFFFFull);
}

// SGI_base frame, offsets from SGI_base: the same layout as the distributor's first words.
inline constexpr std::uint32_t igroupr0 = 0x0080;
inline constexpr std::uint32_t isenabler0 = 0x0100;
inline constexpr std::uint32_t icenabler0 = 0x0180;
inline constexpr std::uint32_t ispendr0 = 0x0200;
inline constexpr std::uint32_t icpendr0 = 0x0280;
inline constexpr std::uint32_t isactiver0 = 0x0300;
inline constexpr std::uint32_t icactiver0 = 0x0380;
inline constexpr std::uint32_t ipriorityr = 0x0400;
inline constexpr std::uint32_t icfgr0 = 0x0C00;
inline constexpr std::uint32_t icfgr1 = 0x0C04;
inline constexpr std::uint32_t igrpmodr0 = 0x0D00;
inline constexpr std::uint32_t nsacr = 0x0E00;

/** @brief One byte of the LPI configuration table: priority (bits [7:2]), bit 1 RES1, enable (bit 0). */
inline constexpr std::uint8_t lpi_prop_res1 = 1u << 1;
inline constexpr std::uint8_t lpi_prop_enable = 1u << 0;
[[nodiscard]] constexpr std::uint8_t lpi_property(std::uint8_t priority, bool enabled) noexcept {
  return static_cast<std::uint8_t>((priority & 0xFC) | lpi_prop_res1 | (enabled ? lpi_prop_enable : 0));
}

} // namespace gicr

// ============================================================================
// Interrupt Translation Service (GITS), GICv3
// ============================================================================

namespace gits {

inline constexpr std::uint32_t ctlr = 0x0000;
inline constexpr std::uint32_t iidr = 0x0004;
inline constexpr std::uint32_t typer = 0x0008;  ///< 64 bits.
inline constexpr std::uint32_t cbaser = 0x0080; ///< 64 bits: the command queue.
inline constexpr std::uint32_t cwriter = 0x0088;
inline constexpr std::uint32_t creadr = 0x0090;
inline constexpr std::uint32_t baser = 0x0100; ///< 8 x 64 bits: the ITS's tables.
inline constexpr std::uint32_t baser_count = 8;
inline constexpr std::uint32_t pidr2 = 0xFFE8;
inline constexpr std::uint32_t translater = 0x1'0040; ///< In the second 64 KiB frame: devices write their EventID here.

inline constexpr std::uint32_t ctlr_enabled = 1u << 0;
inline constexpr std::uint32_t ctlr_quiescent = 1u << 31;

// GITS_TYPER.
inline constexpr std::uint64_t typer_physical = 1u << 0;
inline constexpr std::uint32_t typer_itt_entry_size_shift = 4; ///< Bytes - 1.
inline constexpr std::uint32_t typer_id_bits_shift = 8;        ///< EventID bits - 1.
inline constexpr std::uint32_t typer_dev_bits_shift = 13;      ///< DeviceID bits - 1.
inline constexpr std::uint64_t typer_pta = 1u << 19;           ///< Targets are redistributor addresses, not numbers.
inline constexpr std::uint32_t typer_hcc_shift = 24;           ///< Collections held without a table.
inline constexpr std::uint32_t typer_cid_bits_shift = 32;      ///< With CIL: collection ID bits - 1.
inline constexpr std::uint64_t typer_cil = std::uint64_t{1} << 36;

// GITS_CBASER.
inline constexpr std::uint64_t cbaser_valid = std::uint64_t{1} << 63;
inline constexpr std::uint32_t cbaser_inner_cache_shift = 59;
inline constexpr std::uint32_t cbaser_outer_cache_shift = 53;
inline constexpr std::uint64_t cbaser_size_mask = 0xFF; ///< 4 KiB pages - 1.
// GITS_CWRITER, GITS_CREADR.
inline constexpr std::uint64_t queue_offset_mask = 0xF'FFE0;
inline constexpr std::uint64_t creadr_stalled = 1u << 0;

// GITS_BASER<n>.
inline constexpr std::uint64_t baser_valid = std::uint64_t{1} << 63;
inline constexpr std::uint64_t baser_indirect = std::uint64_t{1} << 62;
inline constexpr std::uint32_t baser_inner_cache_shift = 59;
inline constexpr std::uint32_t baser_type_shift = 56;
inline constexpr std::uint32_t baser_outer_cache_shift = 53;
inline constexpr std::uint32_t baser_entry_size_shift = 48;                   ///< Bytes - 1.
inline constexpr std::uint64_t baser_address_mask = 0x0000'FFFF'FFFF'F000ull; ///< PA[47:12] (4 and 16 KiB pages).
inline constexpr std::uint32_t baser_page_size_shift = 8;                     ///< 0: 4 KiB, 1: 16 KiB, 2: 64 KiB.
inline constexpr std::uint64_t baser_size_mask = 0xFF;                        ///< Pages - 1.
inline constexpr std::uint32_t baser_type_none = 0;
inline constexpr std::uint32_t baser_type_devices = 1;
inline constexpr std::uint32_t baser_type_vpes = 2;
inline constexpr std::uint32_t baser_type_collections = 4;

/** @brief ITS command numbers (the low byte of a command's first doubleword). */
namespace cmd {
inline constexpr std::uint8_t movi = 0x01;
inline constexpr std::uint8_t int_ = 0x03;
inline constexpr std::uint8_t clear = 0x04;
inline constexpr std::uint8_t sync = 0x05;
inline constexpr std::uint8_t mapd = 0x08;
inline constexpr std::uint8_t mapc = 0x09;
inline constexpr std::uint8_t mapti = 0x0A;
inline constexpr std::uint8_t mapi = 0x0B;
inline constexpr std::uint8_t inv = 0x0C;
inline constexpr std::uint8_t invall = 0x0D;
inline constexpr std::uint8_t movall = 0x0E;
inline constexpr std::uint8_t discard = 0x0F;
} // namespace cmd
inline constexpr std::uint32_t command_size = 32;

} // namespace gits

// ============================================================================
// Hypervisor interface: GICv2 GICH_* registers, GICv3 ICH_*_EL2 system registers
// ============================================================================

/** @brief The list-register and control bits both GIC versions share in meaning (`GICH_*` and `ICH_*_EL2`). */
namespace vgic {

// GICH_HCR / ICH_HCR_EL2.
inline constexpr std::uint32_t hcr_en = 1u << 0;       ///< The virtual CPU interface is enabled.
inline constexpr std::uint32_t hcr_uie = 1u << 1;      ///< Maintenance interrupt when at most one LR is valid.
inline constexpr std::uint32_t hcr_lrenpie = 1u << 2;  ///< ... on an EOI with no LR for it (EOICount != 0).
inline constexpr std::uint32_t hcr_npie = 1u << 3;     ///< ... when no LR is pending.
inline constexpr std::uint32_t hcr_vgrp0eie = 1u << 4; ///< ... when virtual Group 0 is enabled.
inline constexpr std::uint32_t hcr_vgrp0die = 1u << 5; ///< ... disabled.
inline constexpr std::uint32_t hcr_vgrp1eie = 1u << 6;
inline constexpr std::uint32_t hcr_vgrp1die = 1u << 7;
inline constexpr std::uint32_t hcr_tdir = 1u << 14; ///< GICv3: trap the guest's ICV_DIR writes.
inline constexpr std::uint32_t hcr_eoicount_shift = 27;

// GICH_MISR / ICH_MISR_EL2: why the maintenance interrupt is asserted.
inline constexpr std::uint32_t misr_eoi = 1u << 0; ///< An LR with the EOI bit was deactivated (see EISR).
inline constexpr std::uint32_t misr_u = 1u << 1;
inline constexpr std::uint32_t misr_lrenp = 1u << 2;
inline constexpr std::uint32_t misr_np = 1u << 3;
inline constexpr std::uint32_t misr_vgrp0e = 1u << 4;
inline constexpr std::uint32_t misr_vgrp0d = 1u << 5;
inline constexpr std::uint32_t misr_vgrp1e = 1u << 6;
inline constexpr std::uint32_t misr_vgrp1d = 1u << 7;

/** @brief The maintenance interrupt's PPI (Arm's recommended INTID; the devicetree says for sure). */
inline constexpr std::uint32_t maintenance_ppi = 25;

} // namespace vgic

/** @brief GICv2 virtualization: the hypervisor control frame (`GICH_*`). The virtual CPU interface (`GICV_*`) has the
 * layout of `gicc`. */
namespace gich {

inline constexpr std::uint32_t hcr = 0x0000;
inline constexpr std::uint32_t vtr = 0x0004;
inline constexpr std::uint32_t vmcr = 0x0008;
inline constexpr std::uint32_t misr = 0x0010;
inline constexpr std::uint32_t eisr0 = 0x0020;
inline constexpr std::uint32_t eisr1 = 0x0024;
inline constexpr std::uint32_t elrsr0 = 0x0030;
inline constexpr std::uint32_t elrsr1 = 0x0034;
inline constexpr std::uint32_t apr = 0x00F0;
inline constexpr std::uint32_t lr0 = 0x0100; ///< `GICH_LR<n>` at `lr0 + 4 * n`, up to 64.

inline constexpr std::uint32_t vtr_list_regs_mask = 0x3F; ///< LRs - 1.
inline constexpr std::uint32_t vtr_pre_bits_shift = 26;   ///< Preemption bits - 1.
inline constexpr std::uint32_t vtr_pri_bits_shift = 29;   ///< Priority bits - 1.

// GICH_LR<n>.
inline constexpr std::uint32_t lr_vintid_mask = 0x3FF;
inline constexpr std::uint32_t lr_pintid_shift = 10; ///< HW = 1: the physical INTID (10 bits).
inline constexpr std::uint32_t lr_pintid_mask = 0x3FF;
inline constexpr std::uint32_t lr_cpuid_shift = 10;    ///< HW = 0, SGIs: the requesting CPU (3 bits).
inline constexpr std::uint32_t lr_eoi = 1u << 19;      ///< HW = 0: maintenance interrupt when deactivated.
inline constexpr std::uint32_t lr_priority_shift = 23; ///< The top 5 bits of the priority.
inline constexpr std::uint32_t lr_state_shift = 28;
inline constexpr std::uint32_t lr_group1 = 1u << 30;
inline constexpr std::uint32_t lr_hw = 1u << 31;

// GICH_VMCR: the guest's view of its GICV_CTLR, PMR and BPRs.
inline constexpr std::uint32_t vmcr_grp0_en = 1u << 0;
inline constexpr std::uint32_t vmcr_grp1_en = 1u << 1;
inline constexpr std::uint32_t vmcr_ack_ctl = 1u << 2;
inline constexpr std::uint32_t vmcr_fiq_en = 1u << 3;
inline constexpr std::uint32_t vmcr_eoimode = 1u << 9;
inline constexpr std::uint32_t vmcr_pmr_shift = 27; ///< The top 5 bits of the priority mask.

} // namespace gich

/** @brief GICv3 virtualization: bits of the `ICH_*_EL2` system registers (AArch32: `ICH_*`, Hyp mode). */
namespace ich {

// ICH_VTR_EL2.
inline constexpr std::uint64_t vtr_list_regs_mask = 0x1F; ///< LRs - 1.
inline constexpr std::uint32_t vtr_pre_bits_shift = 26;   ///< Preemption bits - 1.
inline constexpr std::uint32_t vtr_pri_bits_shift = 29;   ///< Priority bits - 1.

// ICH_LR<n>_EL2 (AArch32: ICH_LR<n> holds bits [31:0], ICH_LRC<n> bits [63:32]).
inline constexpr std::uint64_t lr_vintid_mask = 0xFFFF'FFFFull;
inline constexpr std::uint32_t lr_pintid_shift = 32; ///< HW = 1: the physical INTID (13 bits).
inline constexpr std::uint64_t lr_pintid_mask = 0x1FFF;
inline constexpr std::uint64_t lr_eoi = std::uint64_t{1} << 41; ///< HW = 0: maintenance interrupt when deactivated.
inline constexpr std::uint32_t lr_priority_shift = 48;
inline constexpr std::uint64_t lr_group1 = std::uint64_t{1} << 60;
inline constexpr std::uint64_t lr_hw = std::uint64_t{1} << 61;
inline constexpr std::uint32_t lr_state_shift = 62;

// ICH_VMCR_EL2: the guest's ICV_CTLR, PMR, BPRs and group enables.
inline constexpr std::uint64_t vmcr_eng0 = 1u << 0;
inline constexpr std::uint64_t vmcr_eng1 = 1u << 1;
inline constexpr std::uint64_t vmcr_ack_ctl = 1u << 2;
inline constexpr std::uint64_t vmcr_fiq_en = 1u << 3;
inline constexpr std::uint64_t vmcr_cbpr = 1u << 4;
inline constexpr std::uint64_t vmcr_eoim = 1u << 9;
inline constexpr std::uint32_t vmcr_pmr_shift = 24;

} // namespace ich

// ============================================================================
// System-register CPU interface (ICC), GICv3
// ============================================================================

namespace icc {

// ICC_SRE_EL1/EL2/EL3 (ICC_SRE/ICC_HSRE/ICC_MSRE in AArch32).
inline constexpr std::uint64_t sre_sre = 1u << 0;    ///< Use the system-register interface.
inline constexpr std::uint64_t sre_dfb = 1u << 1;    ///< Disable FIQ bypass.
inline constexpr std::uint64_t sre_dib = 1u << 2;    ///< Disable IRQ bypass.
inline constexpr std::uint64_t sre_enable = 1u << 3; ///< EL2/EL3: lower levels may access their ICC_SRE.

// ICC_IGRPEN0_EL1, ICC_IGRPEN1_EL1.
inline constexpr std::uint64_t igrpen_enable = 1u << 0;
// ICC_IGRPEN1_EL3 (ICC_MGRPEN1).
inline constexpr std::uint64_t igrpen1_el3_enable_grp1ns = 1u << 0;
inline constexpr std::uint64_t igrpen1_el3_enable_grp1s = 1u << 1;

// ICC_CTLR_EL1.
inline constexpr std::uint64_t ctlr_eoimode = 1u << 1;
// ICC_CTLR_EL3 (ICC_MCTLR).
inline constexpr std::uint64_t ctlr_el3_eoimode_el3 = 1u << 2;
inline constexpr std::uint64_t ctlr_el3_eoimode_el1s = 1u << 3;
inline constexpr std::uint64_t ctlr_el3_eoimode_el1ns = 1u << 4;

// ICC_CTLR_EL1 / ICC_CTLR_EL3 read-only fields.
inline constexpr std::uint32_t ctlr_pri_bits_shift = 8; ///< Priority bits - 1.

// ICC_IAR0/1_EL1.
inline constexpr std::uint64_t iar_intid_mask = 0xFFFFFF;

// ICC_SGI0R_EL1, ICC_SGI1R_EL1, ICC_ASGI1R_EL1.
inline constexpr std::uint32_t sgir_aff1_shift = 16;
inline constexpr std::uint32_t sgir_intid_shift = 24;
inline constexpr std::uint32_t sgir_aff2_shift = 32;
inline constexpr std::uint64_t sgir_irm = std::uint64_t{1} << 40; ///< Every CPU but the requester.
inline constexpr std::uint32_t sgir_rs_shift = 44;                ///< Range selector: TargetList covers Aff0 16*RS..
inline constexpr std::uint32_t sgir_aff3_shift = 48;

/** @brief An `ICC_SGI*R` value sending SGI @p intid to the CPUs of one cluster: Aff3.Aff2.Aff1 from @p mpidr,
 * the Aff0 values `16 * rs + n` for each bit n of @p target_list. */
[[nodiscard]] constexpr std::uint64_t sgir_value(std::uint64_t mpidr, std::uint32_t rs, std::uint16_t target_list,
                                                 std::uint32_t intid) noexcept {
  const std::uint64_t aff1 = (mpidr >> 8) & 0xFF;
  const std::uint64_t aff2 = (mpidr >> 16) & 0xFF;
  const std::uint64_t aff3 = (mpidr >> 32) & 0xFF;
  return std::uint64_t{target_list} | (aff1 << sgir_aff1_shift) | (std::uint64_t{intid & 0xF} << sgir_intid_shift) |
         (aff2 << sgir_aff2_shift) | (std::uint64_t{rs & 0xF} << sgir_rs_shift) | (aff3 << sgir_aff3_shift);
}

} // namespace icc

} // namespace structo::arch::arm::gic
