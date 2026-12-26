// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file imsic.hpp
 * @brief `structo::arch::riscv::imsic`: a driver for the RISC-V AIA Incoming MSI Controller, adapted to
 * `structo::hw::irqc_ref`: the calling hart's interrupt file at machine or supervisor level (through the
 * `CsrInterface` policy, `imsic_csr.hpp`), MSIs as interrupt identities, and IPIs by writing other harts'
 * interrupt files.
 *
 * @code
 * namespace riscv = structo::arch::riscv;
 * // QEMU virt (aia=aplic-imsic): supervisor-level interrupt files at 0x2800'0000, 4 KiB per hart.
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x2800'0000), 0x1000 * harts);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static riscv::imsic<riscv::supervisor_imsic_csr> imsic(regs, {}, 0x2800'0000);
 *
 * static const riscv::imsic_hart files[] = {{0, 0x0}, {1, 0x1000}};    // hart -> its file, from the devicetree
 * auto info = imsic.probe();                                            // identities 1 .. info->ids
 * static riscv::irq::line lines[2048];
 * (void)imsic.try_init({}, {reloco::span<riscv::irq::line>(lines, info->ids + 1), files});
 *
 * structo::hw::irqc_ref pic(imsic);
 * auto msi = pic.map_intr(structo::hw::irq_map_data::from_msi(5));      // identity 5
 * (void)pic.setup_intr(*msi, {}, on_msi);
 * // A device writing 5 to imsic.msi_address(hart) raises it; so does pic.send_ipi(...) with ipi_id 5.
 * (void)imsic.dispatch();                                               // from the external interrupt trap
 * @endcode
 *
 * An interrupt file belongs to one hart: enabling, disabling and pending an identity act on the calling hart's
 * file, so each hart sets up the identities it takes (`set_target` to another hart is
 * `error::unsupported_operation`: point the device's MSI at that hart's `msi_address` and set the identity up
 * there). Identities have fixed priorities (a lower number wins); `set_threshold` masks the low ones. MSIs are
 * edge-triggered: a level request is `error::invalid_argument`.
 *
 * An APLIC in MSI delivery mode forwards its wired sources to identities of this file; `aplic::connect` installs
 * an `msi_forwarder`, so `dispatch()` hands those identities to the APLIC's handlers.
 */

#include "irq_common.hpp"

#include "../../hw/irqc_ref.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>

namespace structo::arch::riscv {

/** @brief IMSIC registers: the interrupt file's indirect CSR registers, and its memory-mapped page. */
namespace imsic_regs {
inline constexpr std::uint32_t eidelivery = 0x70;
inline constexpr std::uint32_t eithreshold = 0x72;
inline constexpr std::uint32_t eip0 = 0x80;
inline constexpr std::uint32_t eie0 = 0xC0;
inline constexpr std::uint32_t eidelivery_on = 1;
inline constexpr std::uint64_t seteipnum_le = 0x0; ///< In the file's page: write an identity to pend it.
inline constexpr std::uint64_t file_size = 0x1000;
inline constexpr std::uint32_t topei_id_shift = 16;
inline constexpr std::uint32_t topei_id_mask = 0x7FF;
inline constexpr std::uint32_t max_ids = 2047;
} // namespace imsic_regs

/** @brief One hart's interrupt file, from the devicetree: where its page is in the driver's I/O space. */
struct imsic_hart {
  std::uint32_t hart = 0;
  std::uint64_t file = 0;
};

/** @brief What `imsic::probe` found. */
struct imsic_info {
  std::uint32_t ids = 0; ///< Interrupt identities 1 .. ids (63 .. 2047).
};

/** @brief How `imsic::try_init` sets the calling hart's file up. */
struct imsic_config {
  std::uint32_t threshold = 0; ///< `eithreshold`: identities at or above it are not delivered; 0 = none masked.
};

/** @brief The caller's storage: lines for identities 0 .. `imsic_info::ids`, and the harts' files. */
struct RELOCO_POINTER imsic_storage {
  reloco::span<irq::line> lines;
  reloco::span<const imsic_hart> harts;
};

/** @brief RISC-V IMSIC driver (see the @file docs). */
template <typename CsrInterface, typename Sync = irq::native_sync, typename Hart = irq::single_hart> class imsic {
public:
  static constexpr unsigned xlen = CsrInterface::xlen;
  static_assert(xlen == 32 || xlen == 64, "eip/eie registers are 32 or 64 bits");

  /** @param regs The I/O space holding the harts' interrupt files (for IPIs). @param regs_bus_base The bus
   * address of offset 0 of @p regs, for `msi_address`. */
  explicit imsic(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, CsrInterface csr = CsrInterface{},
                 std::uint64_t regs_bus_base = 0) noexcept
      : regs_(regs), csr_(csr), bus_base_(regs_bus_base) {}

  imsic(const imsic &) = delete;
  imsic &operator=(const imsic &) = delete;
  imsic(imsic &&) = delete;
  imsic &operator=(imsic &&) = delete;

  /**
   * @brief Finds the calling hart's identities, up to @p num_ids (the devicetree's `riscv,num-ids`): the `eie` bits
   * that keep a written 1 (putting back what it found; call with the hart's external interrupt masked). Only the
   * registers covering @p num_ids are touched: some implementations (QEMU's) trap an access past their last
   * identity rather than reading zero.
   */
  [[nodiscard]] reloco::result<imsic_info> probe(std::uint32_t num_ids = imsic_regs::max_ids) const noexcept {
    imsic_info info;
    if (num_ids == 0 || num_ids > imsic_regs::max_ids)
      num_ids = imsic_regs::max_ids;
    for (std::uint32_t r = 0; r < register_count(num_ids); ++r) {
      const std::uint32_t sel = imsic_regs::eie0 + r * step;
      const std::uint64_t old = csr_.read(sel);
      csr_.write(sel, all_ones);
      const std::uint64_t back = csr_.read(sel) & all_ones;
      csr_.write(sel, old);
      if (back == 0)
        break;
      for (std::uint32_t b = xlen; b-- > 0;)
        if (((back >> b) & 1u) != 0) {
          info.ids = r * xlen + b;
          break;
        }
    }
    if (info.ids == 0)
      return reloco::unexpected(reloco::error::not_found);
    return info;
  }

  /** @brief Probes (up to @p num_ids), binds @p storage and sets the calling hart's file up. */
  [[nodiscard]] reloco::result<void> try_init(const imsic_config &cfg,
                                              imsic_storage storage RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                              std::uint32_t num_ids = imsic_regs::max_ids) noexcept {
    cfg_ = cfg;
    RELOCO_ASSIGN_OR_RETURN(info_, probe(num_ids));
    harts_ = storage.harts;
    table_.bind(storage.lines, info_.ids);
    initialized_ = true;
    return try_init_hart();
  }
  /** @brief The calling hart's file (after `try_init` on the boot hart): every identity disabled, the threshold
   * from the configuration, delivery on. */
  [[nodiscard]] reloco::result<void> try_init_hart() const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    csr_.write(imsic_regs::eidelivery, 0);
    for (std::uint32_t r = 0; r < register_count(info_.ids); ++r)
      csr_.write(imsic_regs::eie0 + r * step, 0);
    csr_.write(imsic_regs::eithreshold, cfg_.threshold);
    csr_.write(imsic_regs::eidelivery, imsic_regs::eidelivery_on);
    Sync::after_csr();
    return {};
  }
  /** @brief Stops delivery from the calling hart's file, before it goes offline. */
  [[nodiscard]] reloco::result<void> try_disable_hart() const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    csr_.write(imsic_regs::eidelivery, 0);
    Sync::after_csr();
    return {};
  }

  [[nodiscard]] const imsic_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const imsic_info &info() const && = delete;

  // ------------------------------------------------------------------
  // Per identity, in the calling hart's file
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t id, bool enabled) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (enabled)
      csr_.set(sel_of(imsic_regs::eie0, id), mask_of(id));
    else
      csr_.clear(sel_of(imsic_regs::eie0, id), mask_of(id));
    return {};
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    return (csr_.read(sel_of(imsic_regs::eie0, id)) & mask_of(id)) != 0;
  }
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t id, bool pending) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (pending)
      csr_.set(sel_of(imsic_regs::eip0, id), mask_of(id));
    else
      csr_.clear(sel_of(imsic_regs::eip0, id), mask_of(id));
    return {};
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    return (csr_.read(sel_of(imsic_regs::eip0, id)) & mask_of(id)) != 0;
  }
  /** @brief Identities at or above @p threshold are not delivered to the calling hart; 0 masks none. */
  [[nodiscard]] reloco::result<void> set_threshold(std::uint32_t threshold) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    csr_.write(imsic_regs::eithreshold, threshold);
    return {};
  }
  /** @brief MSIs are edge-triggered: a level request is `error::invalid_argument`. */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t id, hw::irq_config cfg) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (cfg.trigger == hw::irq_trigger::level)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }
  [[nodiscard]] reloco::result<void> claim(std::uint32_t id) noexcept { return checked(id); }
  /** @brief Only the calling hart: an identity is set up in the file of the hart that takes it. */
  [[nodiscard]] reloco::result<void> set_target(std::uint32_t id, std::uint32_t hart) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (hart != Hart::current())
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (const reloco::optional<const hw::irq_source &> src = table_.get(id))
      src->set_target_cpu(hart);
    return {};
  }
  [[nodiscard]] reloco::result<void> route_to_current(std::uint32_t id) const noexcept {
    return set_target(id, Hart::current());
  }

  // ------------------------------------------------------------------
  // MSIs and IPIs
  // ------------------------------------------------------------------

  /** @brief The bus address a device writes an identity to, to interrupt hart @p hart. */
  [[nodiscard]] reloco::result<std::uint64_t> msi_address(std::uint32_t hart) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t file, file_of(hart));
    return bus_base_ + file + imsic_regs::seteipnum_le;
  }
  /** @brief Pends identity @p id in hart @p hart's file (an IPI when it is another hart). */
  [[nodiscard]] reloco::result<void> send_to(std::uint32_t hart, std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t file, file_of(hart));
    Sync::before_ipi();
    return regs_.write(io_address<std::uint32_t, device_io_space>{file + imsic_regs::seteipnum_le}, id);
  }
  /** @brief Pends identity @p id in the files of the harts in @p targets (hart `i` in word `i / 64`). The interrupt
   * file belongs to the driver's own level: @p domain must be 0. */
  [[nodiscard]] reloco::result<void> send_ipi(std::uint32_t id, reloco::span<const std::uint64_t> targets,
                                              hw::irq_security_domain domain = {}) noexcept {
    if (domain.value() != 0)
      return reloco::unexpected(reloco::error::permission_denied);
    RELOCO_RETURN_IF_ERROR(checked(id));
    for (const imsic_hart &h : harts_)
      if (irq::detail::mask_has(targets, h.hart))
        RELOCO_RETURN_IF_ERROR(send_to(h.hart, id));
    return {};
  }

  /** @brief Hands identities `f.first .. f.first + f.count - 1` to another driver (see `aplic::connect`). */
  void set_forwarder(msi_forwarder f RELOCO_LIFETIME_CAPTURE_BY_THIS) const noexcept { forwarder_.set(f); }

  // ------------------------------------------------------------------
  // Taking interrupts
  // ------------------------------------------------------------------

  /** @brief Claims and handles the calling hart's interrupts until none is pending; for the external interrupt
   * trap. Claiming clears the identity's pending bit: there is nothing to end. */
  irq::dispatch_result dispatch() const noexcept {
    irq::dispatch_result r;
    if (!initialized_)
      return r;
    for (;;) {
      const std::uint32_t id = (csr_.claim() >> imsic_regs::topei_id_shift) & imsic_regs::topei_id_mask;
      if (id == 0)
        return r;
      deferred_.set(false);
      const msi_forwarder fwd = forwarder_.get();
      const bool handled = fwd.covers(id) ? (*fwd.handler)(id) : table_.dispatch(id);
      if (handled)
        ++r.handled;
      else
        ++r.unhandled;
      if (!handled || deferred_.get())
        mask(id);
    }
  }

  /** @brief From a handler `dispatch` called: mask the identity until its thread calls `complete_deferred` (an MSI
   * arriving meanwhile stays pending). */
  void defer_to_thread() const noexcept { deferred_.set(true); }
  [[nodiscard]] reloco::result<void> complete_deferred(std::uint32_t id, bool unmask = true) const noexcept {
    return set_enabled(id, unmask);
  }
  [[nodiscard]] reloco::result<void> mask_for_thread(std::uint32_t id) noexcept { return set_enabled(id, false); }

  // ------------------------------------------------------------------
  // Hart hotplug and suspend (see irq_common.hpp): everything is per hart
  // ------------------------------------------------------------------

  /** @brief Words `save_hart`/`restore_hart` use: delivery, threshold, and the enable and pending bits. */
  [[nodiscard]] std::size_t hart_context_words() const noexcept {
    return 2 + std::size_t{register_count(info_.ids)} * (xlen / 32) * 2;
  }
  /** @brief Hart going offline (or suspend): saves its file, pending MSIs included (they are edges: lost
   * otherwise). Follow with `try_disable_hart`. */
  [[nodiscard]] reloco::result<void> save_hart(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    irq::detail::context_cursor<std::uint32_t> cur(words);
    RELOCO_RETURN_IF_ERROR(cur.put(static_cast<std::uint32_t>(csr_.read(imsic_regs::eidelivery))));
    RELOCO_RETURN_IF_ERROR(cur.put(static_cast<std::uint32_t>(csr_.read(imsic_regs::eithreshold))));
    for (std::uint32_t r = 0; r < register_count(info_.ids); ++r) {
      RELOCO_RETURN_IF_ERROR(put_wide(cur, csr_.read(imsic_regs::eie0 + r * step)));
      RELOCO_RETURN_IF_ERROR(put_wide(cur, csr_.read(imsic_regs::eip0 + r * step)));
    }
    return {};
  }
  /** @brief Hart back online, on that hart: writes back its file (pending bits added to what arrived since). */
  [[nodiscard]] reloco::result<void> restore_hart(reloco::span<const std::uint32_t> words) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    irq::detail::context_cursor<const std::uint32_t> cur(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t delivery, cur.get());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t threshold, cur.get());
    csr_.write(imsic_regs::eidelivery, 0);
    csr_.write(imsic_regs::eithreshold, threshold);
    for (std::uint32_t r = 0; r < register_count(info_.ids); ++r) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t eie, get_wide(cur));
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t eip, get_wide(cur));
      csr_.write(imsic_regs::eie0 + r * step, eie);
      csr_.set(imsic_regs::eip0 + r * step, eip);
    }
    csr_.write(imsic_regs::eidelivery, delivery);
    Sync::after_csr();
    return {};
  }

  // ------------------------------------------------------------------
  // irqc_ref
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t id) const & noexcept {
    return table_.try_get(id);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t) && = delete;
  /** @brief MSI vector @p vector is identity @p vector. */
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>>
  msi_source(std::uint32_t vector) const & noexcept {
    return table_.try_get(vector);
  }
  [[nodiscard]] hw::irqc_capabilities capabilities() const noexcept {
    hw::irqc_capabilities caps;
    caps.max_sources = table_.highest();
    caps.supports_msi_mapping = true;
    caps.supports_gsi_mapping = true;
    caps.supports_ipi = true;
    caps.supports_percpu_sources = true;
    return caps;
  }

private:
  /** Selector step between `eip`/`eie` registers: on RV64 only the even-numbered ones exist. */
  static constexpr std::uint32_t step = xlen / 32;
  static constexpr std::uint64_t all_ones = xlen == 64 ? ~std::uint64_t{0} : std::uint64_t{0xFFFF'FFFFu};

  [[nodiscard]] static constexpr std::uint32_t register_count(std::uint32_t highest) noexcept {
    return highest / xlen + 1;
  }
  [[nodiscard]] static constexpr std::uint32_t sel_of(std::uint32_t base, std::uint32_t id) noexcept {
    return base + (id / xlen) * step;
  }
  [[nodiscard]] static constexpr std::uint64_t mask_of(std::uint32_t id) noexcept {
    return std::uint64_t{1} << (id % xlen);
  }
  [[nodiscard]] static reloco::result<void> put_wide(irq::detail::context_cursor<std::uint32_t> &cur,
                                                     std::uint64_t v) noexcept {
    RELOCO_RETURN_IF_ERROR(cur.put(static_cast<std::uint32_t>(v)));
    return xlen == 64 ? cur.put(static_cast<std::uint32_t>(v >> 32)) : reloco::result<void>{};
  }
  [[nodiscard]] static reloco::result<std::uint64_t>
  get_wide(irq::detail::context_cursor<const std::uint32_t> &cur) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, cur.get());
    if constexpr (xlen == 64) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, cur.get());
      return (std::uint64_t{hi} << 32) | lo;
    } else {
      return std::uint64_t{lo};
    }
  }

  [[nodiscard]] reloco::result<void> ready() const noexcept {
    return initialized_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::invalid_argument);
  }
  [[nodiscard]] reloco::result<void> checked(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (id == 0 || id > info_.ids)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }
  [[nodiscard]] reloco::result<std::uint64_t> file_of(std::uint32_t hart) const noexcept {
    for (const imsic_hart &h : harts_)
      if (h.hart == hart)
        return h.file;
    return reloco::unexpected(reloco::error::not_found);
  }
  void mask(std::uint32_t id) const noexcept {
    if (id <= info_.ids)
      csr_.clear(sel_of(imsic_regs::eie0, id), mask_of(id));
    if (const reloco::optional<const hw::irq_source &> src = table_.get(id); src && !deferred_.get())
      src->set_enabled(false);
  }

  io_space_ref<device_io_space> regs_;
  CsrInterface csr_;
  std::uint64_t bus_base_;
  imsic_config cfg_{};
  imsic_info info_{};
  reloco::span<const imsic_hart> harts_{};
  irq::detail::line_table table_;
  /// The driver `dispatch` hands a range of identities to (an APLIC, which holds this driver too).
  reloco::cell<msi_forwarder> forwarder_{};
  bool initialized_ = false;
  /// Set by a handler (through `defer_to_thread`) while `dispatch` runs it.
  reloco::cell<bool> deferred_{false};
};

} // namespace structo::arch::riscv

template <typename CsrInterface, typename Sync, typename Hart>
struct structo::hw::irqc_traits<structo::arch::riscv::imsic<CsrInterface, Sync, Hart>>
    : structo::arch::riscv::irq::detail::irqc_glue<structo::arch::riscv::imsic<CsrInterface, Sync, Hart>> {
  static reloco::result<void> send_ipi(structo::arch::riscv::imsic<CsrInterface, Sync, Hart> &d,
                                       reloco::span<const std::uint64_t> targets,
                                       structo::hw::irq_security_domain domain, std::uint32_t ipi_id) noexcept {
    return d.send_ipi(ipi_id, targets, domain);
  }
};
