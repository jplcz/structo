// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gic_regs.hpp
 * @brief Register maps of the Arm Generic Interrupt Controller, versions 2 and 3: the distributor (`GICD_*`, both
 * versions), the GICv2 memory-mapped CPU interface (`GICC_*`) and the GICv3 redistributor (`GICR_*`). Shared by the
 * drivers (`gicv2.hpp`, `gicv3.hpp`) and any model of the same layout. Offsets are bytes from the start of each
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
inline constexpr std::uint32_t max_intids = 1020;     ///< INTIDs 0..1019 (LPIs and extended ranges are not covered).
inline constexpr std::uint32_t spurious_g1s = 1020;   ///< GICv3, EL3 only: a Secure Group 1 interrupt is pending.
inline constexpr std::uint32_t spurious_g1ns = 1021;  ///< GICv3, EL3 only: a Non-secure Group 1 interrupt is pending.
inline constexpr std::uint32_t spurious_other = 1022; ///< GICv2: the pending interrupt is of the other group.
inline constexpr std::uint32_t spurious = 1023;       ///< Nothing to acknowledge.

/** @brief Whether @p intid is a real interrupt rather than one of the special values 1020..1023. */
[[nodiscard]] constexpr bool is_special_intid(std::uint32_t intid) noexcept { return intid >= 1020 && intid <= 1023; }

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
inline constexpr std::uint32_t pidr2_v2 = 0x0FE8;  ///< GICv2 `ICPIDR2`: ArchRev in bits [7:4].
inline constexpr std::uint32_t pidr2_v3 = 0xFFE8;  ///< GICv3 `GICD_PIDR2`: ArchRev in bits [7:4].

/** @brief Offset of `GICD_IROUTER<intid>` (GICv3). */
[[nodiscard]] constexpr std::uint32_t irouter_of(std::uint32_t intid) noexcept { return irouter + intid * 8; }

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

/** @brief Number of INTIDs below 1020 the distributor implements, from `GICD_TYPER`. */
[[nodiscard]] constexpr std::uint32_t lines_from_typer(std::uint32_t typer_value) noexcept {
  const std::uint32_t lines = 32 * ((typer_value & typer_it_lines_mask) + 1);
  return lines > max_intids ? max_intids : lines;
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

inline constexpr std::uint32_t ctlr_rwp = 1u << 3;
inline constexpr std::uint64_t typer_vlpis = 1u << 1;
inline constexpr std::uint64_t typer_last = 1u << 4;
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

} // namespace gicr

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
