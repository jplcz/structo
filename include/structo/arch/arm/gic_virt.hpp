// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gic_virt.hpp
 * @brief What the GIC hypervisor-interface drivers (`gicv2_hyp.hpp`, `gicv3_hyp.hpp`) share: a virtual interrupt as
 * a list register holds it (`gic::virtual_interrupt`), its GICv2 (`GICH_LR`) and GICv3 (`ICH_LR_EL2`) encodings,
 * the maintenance status, and a vCPU's saved interface state (`gic::vcpu_state`, list registers in caller storage).
 *
 * A hypervisor makes an interrupt pending in a guest by writing it into a free list register; the guest acknowledges
 * and ends it through its virtual CPU interface (`GICV_*` on GICv2, the `ICC_*` registers redirected to `ICV_*` on
 * GICv3) as if it were physical. A *hardware* virtual interrupt (`hw`) is tied to a physical one the hypervisor left
 * active (`config::split_eoi` and `defer_deactivation()` on the physical driver): the guest's deactivation
 * deactivates the physical interrupt too. A software one can ask for a maintenance interrupt when the guest
 * deactivates it (`eoi_maintenance`), so the hypervisor learns its list register is free.
 */

#include "gic_regs.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/span.hpp>

#include <cstdint>

namespace structo::arch::arm::gic {

/** @brief A list register's state. */
enum class lr_state : std::uint8_t {
  invalid = 0, ///< Free.
  pending = 1,
  active = 2,
  pending_active = 3,
};

/** @brief One virtual interrupt, as a list register holds it. */
struct RELOCO_COPYABLE virtual_interrupt {
  std::uint32_t vintid = 0;     ///< The INTID the guest sees.
  std::uint8_t priority = 0xA0; ///< The guest-visible priority (GICv2 keeps its top 5 bits).
  bool group1 = true;           ///< Virtual Group 1 (vIRQ), or Group 0 (vFIQ when the guest's `FIQEn` is set).
  lr_state state = lr_state::pending;
  bool hw = false;              ///< Tied to physical interrupt `pintid` (16..1019, or an extended one on GICv3).
  std::uint32_t pintid = 0;     ///< With `hw`.
  bool eoi_maintenance = false; ///< Without `hw`: a maintenance interrupt when the guest deactivates it.
  std::uint32_t source_cpu = 0; ///< GICv2, a software virtual SGI: the CPU the guest reads as its sender.

  friend constexpr bool operator==(const virtual_interrupt &a, const virtual_interrupt &b) noexcept {
    return a.vintid == b.vintid && a.priority == b.priority && a.group1 == b.group1 && a.state == b.state &&
           a.hw == b.hw && a.pintid == b.pintid && a.eoi_maintenance == b.eoi_maintenance &&
           a.source_cpu == b.source_cpu;
  }
  friend constexpr bool operator!=(const virtual_interrupt &a, const virtual_interrupt &b) noexcept {
    return !(a == b);
  }
};

/** @brief What the hypervisor interface implements (`probe`). */
struct RELOCO_COPYABLE hyp_info {
  std::uint32_t list_regs = 0; ///< List registers: the size of `vcpu_state::lrs`.
  std::uint32_t pri_bits = 0;  ///< Virtual priority bits.
  std::uint32_t pre_bits = 0;  ///< Virtual preemption bits.
  std::uint32_t apr_regs = 1;  ///< Active-priority registers per group (`ICH_AP0R<n>`/`AP1R<n>`; GICv2: 1).
};

/** @brief Why the maintenance interrupt is asserted, and which list registers it concerns. */
struct RELOCO_COPYABLE maintenance_status {
  std::uint32_t misr = 0;      ///< `gic::vgic::misr_*` bits.
  std::uint64_t eoi_lrs = 0;   ///< LRs whose interrupt the guest deactivated with `eoi_maintenance` (EISR).
  std::uint64_t empty_lrs = 0; ///< LRs holding nothing (ELRSR).
};

/** @brief A vCPU's virtual CPU interface, saved when it is switched out and restored when it runs again. `lrs` is
 * caller storage, `hyp_info::list_regs` entries (raw list-register values). */
struct RELOCO_POINTER vcpu_state {
  std::uint64_t hcr = 0;
  std::uint64_t vmcr = 0;
  reloco::array<std::uint32_t, 4> ap0r{}; ///< GICv2: unused.
  reloco::array<std::uint32_t, 4> ap1r{}; ///< GICv2: `GICH_APR` in `ap1r[0]`.
  reloco::span<std::uint64_t> lrs{};
};

namespace detail {

/** @brief The `GICH_LR` value of @p v; `error::invalid_argument` for what a GICv2 list register cannot hold. */
[[nodiscard]] inline reloco::result<std::uint32_t> encode_lr_v2(const virtual_interrupt &v) noexcept {
  namespace h = gich;
  if (v.vintid > h::lr_vintid_mask)
    return reloco::unexpected(reloco::error::invalid_argument);
  std::uint32_t lr = v.vintid | (static_cast<std::uint32_t>(v.priority >> 3) << h::lr_priority_shift) |
                     (static_cast<std::uint32_t>(v.state) << h::lr_state_shift) | (v.group1 ? h::lr_group1 : 0);
  if (v.hw) {
    if (v.pintid < ppi_base || v.pintid > max_spi_intid)
      return reloco::unexpected(reloco::error::invalid_argument);
    return lr | h::lr_hw | (v.pintid << h::lr_pintid_shift);
  }
  if (v.source_cpu > 7)
    return reloco::unexpected(reloco::error::invalid_argument);
  return lr | (v.eoi_maintenance ? h::lr_eoi : 0) | (v.vintid < sgi_count ? v.source_cpu << h::lr_cpuid_shift : 0);
}
[[nodiscard]] constexpr virtual_interrupt decode_lr_v2(std::uint32_t lr) noexcept {
  namespace h = gich;
  virtual_interrupt v;
  v.vintid = lr & h::lr_vintid_mask;
  v.priority = static_cast<std::uint8_t>(((lr >> h::lr_priority_shift) & 0x1F) << 3);
  v.state = static_cast<lr_state>((lr >> h::lr_state_shift) & 3);
  v.group1 = (lr & h::lr_group1) != 0;
  v.hw = (lr & h::lr_hw) != 0;
  if (v.hw) {
    v.pintid = (lr >> h::lr_pintid_shift) & h::lr_pintid_mask;
  } else {
    v.eoi_maintenance = (lr & h::lr_eoi) != 0;
    v.source_cpu = v.vintid < sgi_count ? (lr >> h::lr_cpuid_shift) & 7 : 0;
  }
  return v;
}

/** @brief The `ICH_LR<n>_EL2` value of @p v; `error::invalid_argument` for what it cannot hold. */
[[nodiscard]] inline reloco::result<std::uint64_t> encode_lr_v3(const virtual_interrupt &v) noexcept {
  namespace c = ich;
  std::uint64_t lr = std::uint64_t{v.vintid} | (std::uint64_t{v.priority} << c::lr_priority_shift) |
                     (static_cast<std::uint64_t>(v.state) << c::lr_state_shift) | (v.group1 ? c::lr_group1 : 0);
  if (v.hw) {
    if (v.pintid < ppi_base || v.pintid > c::lr_pintid_mask || is_special_intid(v.pintid))
      return reloco::unexpected(reloco::error::invalid_argument);
    return lr | c::lr_hw | (std::uint64_t{v.pintid} << c::lr_pintid_shift);
  }
  return lr | (v.eoi_maintenance ? c::lr_eoi : 0);
}
[[nodiscard]] constexpr virtual_interrupt decode_lr_v3(std::uint64_t lr) noexcept {
  namespace c = ich;
  virtual_interrupt v;
  v.vintid = static_cast<std::uint32_t>(lr & c::lr_vintid_mask);
  v.priority = static_cast<std::uint8_t>(lr >> c::lr_priority_shift);
  v.state = static_cast<lr_state>((lr >> c::lr_state_shift) & 3);
  v.group1 = (lr & c::lr_group1) != 0;
  v.hw = (lr & c::lr_hw) != 0;
  if (v.hw)
    v.pintid = static_cast<std::uint32_t>((lr >> c::lr_pintid_shift) & c::lr_pintid_mask);
  else
    v.eoi_maintenance = (lr & c::lr_eoi) != 0;
  return v;
}

/** @brief The lowest set bit of @p mask below @p count, or @p count. */
[[nodiscard]] constexpr std::uint32_t first_set(std::uint64_t mask, std::uint32_t count) noexcept {
  for (std::uint32_t i = 0; i < count; ++i)
    if (((mask >> i) & 1u) != 0)
      return i;
  return count;
}

} // namespace detail

} // namespace structo::arch::arm::gic
