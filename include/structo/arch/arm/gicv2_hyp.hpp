// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv2_hyp.hpp
 * @brief `structo::arch::arm::gicv2_hyp`: the hypervisor side of the GICv2 virtualization extensions, the
 * memory-mapped `GICH_*` frame. It puts virtual interrupts in list registers, reports maintenance, and saves and
 * restores a vCPU's virtual CPU interface. The guest drives the virtual CPU interface (`GICV_*`) with `gicv2`. See
 * `gic_virt.hpp` for the model.
 *
 * @code
 * namespace arm = structo::arch::arm;
 * // QEMU virt with virtualization=on: GICH at 0x0803'0000, GICV at 0x0804'0000.
 * static arm::gicv2_hyp<> hyp(regs, 0x3'0000);
 * (void)hyp.try_init();
 * arm::gic::virtual_interrupt v;
 * v.vintid = 27;
 * v.eoi_maintenance = true;
 * auto lr = hyp.inject(v);                    // pending in the guest
 * // In the maintenance interrupt (PPI 25) handler:
 * auto status = hyp.maintenance();            // which LRs the guest finished
 * (void)hyp.retire(status->eoi_lrs);
 * @endcode
 *
 * The driver touches the calling CPU's `GICH` frame (banked per CPU at the same address); a hypervisor drives it
 * from the CPU the vCPU runs on.
 */

#include "gic_common.hpp"
#include "gic_virt.hpp"

#include "../../io_space_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstdint>

namespace structo::arch::arm {

/** @brief GICv2 hypervisor interface (`GICH_*`). @tparam Sync barrier policy. */
template <typename Sync = gic::native_sync> class RELOCO_OWNER gicv2_hyp {
public:
  /** @param regs The register space. @param gich_base Offset of the `GICH` frame in it. */
  gicv2_hyp(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t gich_base) noexcept
      : regs_(regs, gich_base) {}

  gicv2_hyp(const gicv2_hyp &) = delete;
  gicv2_hyp &operator=(const gicv2_hyp &) = delete;

  /** @brief Reads `GICH_VTR`. */
  [[nodiscard]] reloco::result<gic::hyp_info> probe() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t vtr, regs_.read32(gic::gich::vtr));
    gic::hyp_info info;
    info.list_regs = (vtr & gic::gich::vtr_list_regs_mask) + 1;
    info.pre_bits = ((vtr >> gic::gich::vtr_pre_bits_shift) & 7) + 1;
    info.pri_bits = ((vtr >> gic::gich::vtr_pri_bits_shift) & 7) + 1;
    info.apr_regs = 1;
    return info;
  }

  /** @brief Clears every list register and the active priorities, then enables the virtual CPU interface with the
   * maintenance conditions in @p controls (`gic::vgic::hcr_*`, besides `hcr_en`). */
  [[nodiscard]] reloco::result<void> try_init(std::uint32_t controls = 0) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const gic::hyp_info info, probe());
    info_ = info;
    RELOCO_RETURN_IF_ERROR(regs_.write32(gic::gich::hcr, 0));
    for (std::uint32_t n = 0; n < info_.list_regs; ++n)
      RELOCO_RETURN_IF_ERROR(regs_.write32(lr_offset(n), 0));
    RELOCO_RETURN_IF_ERROR(regs_.write32(gic::gich::apr, 0));
    initialized_ = true;
    return set_controls(controls);
  }

  [[nodiscard]] const gic::hyp_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const gic::hyp_info &info() const && = delete;

  /** @brief Sets `GICH_HCR` to `hcr_en` plus @p controls. */
  [[nodiscard]] reloco::result<void> set_controls(std::uint32_t controls) noexcept {
    return regs_.write32(gic::gich::hcr, controls | gic::vgic::hcr_en);
  }
  /** @brief Sets the guest's view of its CPU interface (`GICH_VMCR`, `gic::gich::vmcr_*`). */
  [[nodiscard]] reloco::result<void> set_vmcr(std::uint32_t vmcr) noexcept {
    return regs_.write32(gic::gich::vmcr, vmcr);
  }
  [[nodiscard]] reloco::result<std::uint32_t> vmcr() const noexcept { return regs_.read32(gic::gich::vmcr); }

  /** @brief Puts @p v in a free list register; returns which. `error::resource_exhausted` when none is free. */
  [[nodiscard]] reloco::result<std::uint32_t> inject(const gic::virtual_interrupt &v) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t empty, empty_lrs());
    const std::uint32_t n = gic::detail::first_set(empty, info_.list_regs);
    if (n == info_.list_regs)
      return reloco::unexpected(reloco::error::resource_exhausted);
    RELOCO_RETURN_IF_ERROR(write_lr(n, v));
    return n;
  }
  /** @brief Writes list register @p n. */
  [[nodiscard]] reloco::result<void> write_lr(std::uint32_t n, const gic::virtual_interrupt &v) noexcept {
    RELOCO_RETURN_IF_ERROR(check_lr(n));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t raw, gic::detail::encode_lr_v2(v));
    return regs_.write32(lr_offset(n), raw);
  }
  [[nodiscard]] reloco::result<gic::virtual_interrupt> read_lr(std::uint32_t n) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_lr(n));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t raw, regs_.read32(lr_offset(n)));
    return gic::detail::decode_lr_v2(raw);
  }
  [[nodiscard]] reloco::result<void> clear_lr(std::uint32_t n) noexcept {
    RELOCO_RETURN_IF_ERROR(check_lr(n));
    return regs_.write32(lr_offset(n), 0);
  }

  /** @brief The list registers holding nothing (`GICH_ELRSR0/1`). */
  [[nodiscard]] reloco::result<std::uint64_t> empty_lrs() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, regs_.read32(gic::gich::elrsr0));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, regs_.read32(gic::gich::elrsr1));
    return ((std::uint64_t{hi} << 32) | lo) & lr_mask();
  }
  /** @brief Why the maintenance interrupt is asserted (`GICH_MISR`, `EISR`, `ELRSR`). */
  [[nodiscard]] reloco::result<gic::maintenance_status> maintenance() const noexcept {
    gic::maintenance_status m;
    RELOCO_ASSIGN_OR_RETURN(m.misr, regs_.read32(gic::gich::misr));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, regs_.read32(gic::gich::eisr0));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, regs_.read32(gic::gich::eisr1));
    m.eoi_lrs = ((std::uint64_t{hi} << 32) | lo) & lr_mask();
    RELOCO_ASSIGN_OR_RETURN(m.empty_lrs, empty_lrs());
    return m;
  }
  /** @brief Clears the list registers in @p lrs (e.g. `maintenance().eoi_lrs`), which deasserts their EOI
   * maintenance. */
  [[nodiscard]] reloco::result<void> retire(std::uint64_t lrs) noexcept {
    for (std::uint32_t n = 0; n < info_.list_regs; ++n)
      if (((lrs >> n) & 1u) != 0)
        RELOCO_RETURN_IF_ERROR(clear_lr(n));
    return {};
  }

  /** @brief Saves the running vCPU's interface into @p state (`state.lrs`: `info().list_regs` entries) and
   * disables the virtual CPU interface. */
  [[nodiscard]] reloco::result<void> save(gic::vcpu_state &state) noexcept {
    RELOCO_RETURN_IF_ERROR(check_state(state));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hcr, regs_.read32(gic::gich::hcr));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t vmcr_value, regs_.read32(gic::gich::vmcr));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t apr, regs_.read32(gic::gich::apr));
    state.hcr = hcr;
    state.vmcr = vmcr_value;
    state.ap1r[0] = apr;
    for (std::uint32_t n = 0; n < info_.list_regs; ++n) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t raw, regs_.read32(lr_offset(n)));
      state.lrs[n] = raw;
    }
    return regs_.write32(gic::gich::hcr, 0);
  }
  /** @brief Loads a vCPU's interface from @p state (as `save` left it) and enables it as it was. */
  [[nodiscard]] reloco::result<void> restore(const gic::vcpu_state &state) noexcept {
    RELOCO_RETURN_IF_ERROR(check_state(state));
    RELOCO_RETURN_IF_ERROR(regs_.write32(gic::gich::vmcr, static_cast<std::uint32_t>(state.vmcr)));
    RELOCO_RETURN_IF_ERROR(regs_.write32(gic::gich::apr, state.ap1r[0]));
    for (std::uint32_t n = 0; n < info_.list_regs; ++n)
      RELOCO_RETURN_IF_ERROR(regs_.write32(lr_offset(n), static_cast<std::uint32_t>(state.lrs[n])));
    return regs_.write32(gic::gich::hcr, static_cast<std::uint32_t>(state.hcr));
  }

private:
  [[nodiscard]] static constexpr std::uint32_t lr_offset(std::uint32_t n) noexcept { return gic::gich::lr0 + n * 4; }
  [[nodiscard]] std::uint64_t lr_mask() const noexcept {
    return info_.list_regs >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << info_.list_regs) - 1;
  }
  [[nodiscard]] reloco::result<void> check_lr(std::uint32_t n) const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (n >= info_.list_regs)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }
  [[nodiscard]] reloco::result<void> check_state(const gic::vcpu_state &state) const noexcept {
    if (!initialized_ || state.lrs.size() < info_.list_regs)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }

  gic::detail::intid_regs regs_;
  gic::hyp_info info_{};
  bool initialized_ = false;
};

} // namespace structo::arch::arm
