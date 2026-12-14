// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3_hyp.hpp
 * @brief `structo::arch::arm::gicv3_hyp<HypInterface>`: the hypervisor side of GICv3 virtualization, the
 * `ICH_*_EL2` system registers (AArch32: `ICH_*` in Hyp mode), reached through the `HypInterface` policy:
 * `arm64::gicv3_hyp_interface`, `arm::gicv3_hyp_interface`, or a model in host tests. It puts virtual interrupts in
 * list registers, reports maintenance, and saves and restores a vCPU's virtual CPU interface. The guest, with
 * `HCR_EL2.IMO`/`FMO` set, drives its `ICC_*` registers (redirected to `ICV_*`) with `gicv3`. See `gic_virt.hpp`.
 *
 * Run it at EL2 on the CPU the vCPU runs on; the physical `gicv3` there must have given EL2 system-register access
 * (`try_init` at EL2 does).
 *
 * @code
 * struct my_hyp_interface {   // all noexcept
 *   std::uint64_t read_hcr() const;    void write_hcr(std::uint64_t);   // ICH_HCR_EL2
 *   std::uint64_t read_vtr() const;                                     // ICH_VTR_EL2
 *   std::uint64_t read_vmcr() const;   void write_vmcr(std::uint64_t);  // ICH_VMCR_EL2
 *   std::uint64_t read_misr() const;   std::uint64_t read_eisr() const;   std::uint64_t read_elrsr() const;
 *   std::uint32_t read_ap0r(std::uint32_t n) const;   void write_ap0r(std::uint32_t n, std::uint32_t);
 *   std::uint32_t read_ap1r(std::uint32_t n) const;   void write_ap1r(std::uint32_t n, std::uint32_t);
 *   std::uint64_t read_lr(std::uint32_t n) const;     void write_lr(std::uint32_t n, std::uint64_t); // 0..15
 * };
 * @endcode
 */

#include "gic_common.hpp"
#include "gic_virt.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstdint>

namespace structo::arch::arm {

/** @brief GICv3 hypervisor interface (`ICH_*_EL2`). @tparam HypInterface the system-register policy.
 * @tparam Sync barrier policy. */
template <typename HypInterface, typename Sync = gic::native_sync> class RELOCO_OWNER gicv3_hyp {
public:
  /** @brief The most list registers GICv3 has. */
  static constexpr std::uint32_t max_list_regs = 16;

  explicit gicv3_hyp(HypInterface hyp = HypInterface()) noexcept : hyp_(hyp) {}

  gicv3_hyp(const gicv3_hyp &) = delete;
  gicv3_hyp &operator=(const gicv3_hyp &) = delete;

  /** @brief Reads `ICH_VTR_EL2`. */
  [[nodiscard]] gic::hyp_info probe() const noexcept {
    const std::uint64_t vtr = hyp_.read_vtr();
    gic::hyp_info info;
    info.list_regs = static_cast<std::uint32_t>(vtr & gic::ich::vtr_list_regs_mask) + 1;
    info.pre_bits = static_cast<std::uint32_t>((vtr >> gic::ich::vtr_pre_bits_shift) & 7) + 1;
    info.pri_bits = static_cast<std::uint32_t>((vtr >> gic::ich::vtr_pri_bits_shift) & 7) + 1;
    // 5 preemption bits: one active-priority register per group; 6: two; 7: four.
    info.apr_regs = info.pre_bits >= 7 ? 4 : info.pre_bits == 6 ? 2 : 1;
    return info;
  }

  /** @brief Clears every list register and the active priorities, then enables the virtual CPU interface with the
   * maintenance conditions in @p controls (`gic::vgic::hcr_*`, besides `hcr_en`). */
  [[nodiscard]] reloco::result<void> try_init(std::uint64_t controls = 0) noexcept {
    info_ = probe();
    hyp_.write_hcr(0);
    for (std::uint32_t n = 0; n < info_.list_regs; ++n)
      hyp_.write_lr(n, 0);
    for (std::uint32_t n = 0; n < info_.apr_regs; ++n) {
      hyp_.write_ap0r(n, 0);
      hyp_.write_ap1r(n, 0);
    }
    initialized_ = true;
    return set_controls(controls);
  }

  [[nodiscard]] const gic::hyp_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const gic::hyp_info &info() const && = delete;
  [[nodiscard]] HypInterface &hyp_interface() & noexcept RELOCO_LIFETIMEBOUND { return hyp_; }
  HypInterface &hyp_interface() && = delete;

  /** @brief Sets `ICH_HCR_EL2` to `hcr_en` plus @p controls. */
  [[nodiscard]] reloco::result<void> set_controls(std::uint64_t controls) noexcept {
    hyp_.write_hcr(controls | gic::vgic::hcr_en);
    Sync::isb();
    return {};
  }
  /** @brief Sets the guest's view of its CPU interface (`ICH_VMCR_EL2`, `gic::ich::vmcr_*`). */
  [[nodiscard]] reloco::result<void> set_vmcr(std::uint64_t vmcr_value) noexcept {
    hyp_.write_vmcr(vmcr_value);
    return {};
  }
  [[nodiscard]] std::uint64_t vmcr() const noexcept { return hyp_.read_vmcr(); }

  /** @brief Puts @p v in a free list register; returns which. `error::resource_exhausted` when none is free. */
  [[nodiscard]] reloco::result<std::uint32_t> inject(const gic::virtual_interrupt &v) noexcept {
    RELOCO_RETURN_IF_ERROR(check_init());
    const std::uint32_t n = gic::detail::first_set(empty_lrs(), info_.list_regs);
    if (n == info_.list_regs)
      return reloco::unexpected(reloco::error::resource_exhausted);
    RELOCO_RETURN_IF_ERROR(write_lr(n, v));
    return n;
  }
  [[nodiscard]] reloco::result<void> write_lr(std::uint32_t n, const gic::virtual_interrupt &v) noexcept {
    RELOCO_RETURN_IF_ERROR(check_lr(n));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t raw, gic::detail::encode_lr_v3(v));
    hyp_.write_lr(n, raw);
    Sync::isb();
    return {};
  }
  [[nodiscard]] reloco::result<gic::virtual_interrupt> read_lr(std::uint32_t n) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_lr(n));
    return gic::detail::decode_lr_v3(hyp_.read_lr(n));
  }
  [[nodiscard]] reloco::result<void> clear_lr(std::uint32_t n) noexcept {
    RELOCO_RETURN_IF_ERROR(check_lr(n));
    hyp_.write_lr(n, 0);
    Sync::isb();
    return {};
  }

  /** @brief The list registers holding nothing (`ICH_ELRSR_EL2`). */
  [[nodiscard]] std::uint64_t empty_lrs() const noexcept { return hyp_.read_elrsr() & lr_mask(); }
  /** @brief Why the maintenance interrupt is asserted (`ICH_MISR_EL2`, `EISR`, `ELRSR`). */
  [[nodiscard]] gic::maintenance_status maintenance() const noexcept {
    gic::maintenance_status m;
    m.misr = static_cast<std::uint32_t>(hyp_.read_misr());
    m.eoi_lrs = hyp_.read_eisr() & lr_mask();
    m.empty_lrs = empty_lrs();
    return m;
  }
  /** @brief Clears the list registers in @p lrs (e.g. `maintenance().eoi_lrs`). */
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
    state.hcr = hyp_.read_hcr();
    state.vmcr = hyp_.read_vmcr();
    for (std::uint32_t n = 0; n < info_.apr_regs; ++n) {
      state.ap0r[n] = hyp_.read_ap0r(n);
      state.ap1r[n] = hyp_.read_ap1r(n);
    }
    for (std::uint32_t n = 0; n < info_.list_regs; ++n)
      state.lrs[n] = hyp_.read_lr(n);
    hyp_.write_hcr(0);
    Sync::isb();
    return {};
  }
  /** @brief Loads a vCPU's interface from @p state (as `save` left it) and enables it as it was. */
  [[nodiscard]] reloco::result<void> restore(const gic::vcpu_state &state) noexcept {
    RELOCO_RETURN_IF_ERROR(check_state(state));
    hyp_.write_vmcr(state.vmcr);
    for (std::uint32_t n = 0; n < info_.apr_regs; ++n) {
      hyp_.write_ap0r(n, state.ap0r[n]);
      hyp_.write_ap1r(n, state.ap1r[n]);
    }
    for (std::uint32_t n = 0; n < info_.list_regs; ++n)
      hyp_.write_lr(n, state.lrs[n]);
    hyp_.write_hcr(state.hcr);
    Sync::isb();
    return {};
  }

private:
  [[nodiscard]] std::uint64_t lr_mask() const noexcept { return (std::uint64_t{1} << info_.list_regs) - 1; }
  [[nodiscard]] reloco::result<void> check_init() const noexcept {
    return initialized_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::invalid_argument);
  }
  [[nodiscard]] reloco::result<void> check_lr(std::uint32_t n) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_init());
    if (n >= info_.list_regs)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }
  [[nodiscard]] reloco::result<void> check_state(const gic::vcpu_state &state) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_init());
    if (state.lrs.size() < info_.list_regs)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }

  HypInterface hyp_;
  gic::hyp_info info_{};
  bool initialized_ = false;
};

} // namespace structo::arch::arm
