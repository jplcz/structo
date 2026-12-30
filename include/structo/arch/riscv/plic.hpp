// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file plic.hpp
 * @brief `structo::arch::riscv::plic`: a driver for the RISC-V Platform-Level Interrupt Controller (the RISC-V
 * PLIC specification 1.0.0; SiFive's PLIC and its many copies), adapted to `structo::hw::irqc_ref`, at machine or
 * supervisor level, on RV32 and RV64.
 *
 * @code
 * // QEMU virt (aia=none): the PLIC at 0x0c00'0000; hart 0's contexts are 0 (M) and 1 (S).
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x0c00'0000), 0x60'0000);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static structo::arch::riscv::plic<> plic(regs, 0x0);
 *
 * namespace irq = structo::arch::riscv::irq;
 * static const structo::arch::riscv::plic_context contexts[] = {   // from interrupts-extended
 *     {0, irq::privilege::machine}, {0, irq::privilege::supervisor}};
 * auto info = plic.probe(95);                                       // riscv,ndev bounds the search
 * static irq::line lines[1024];                                     // info->sources + 1 are used
 *
 * structo::arch::riscv::plic_config cfg;                            // supervisor level by default
 * (void)plic.try_init(cfg, {reloco::span<irq::line>(lines, info->sources + 1), contexts});
 *
 * structo::hw::irqc_ref pic(plic);
 * auto uart = pic.map_intr(structo::hw::irq_map_data::from_gsi(10));
 * (void)pic.setup_intr(*uart, {}, on_uart);
 * // From the supervisor external interrupt (scause 9):
 * (void)plic.dispatch();                                            // claim, call handlers, complete
 * @endcode
 *
 * Interrupts are routed by enabling them in a hart's context: `set_target` moves a source's enable to another
 * hart's context of the driver's level (the target is kept in the source's `target_cpu`). The PLIC has no
 * software-settable pending state, no trigger configuration (the gateways are fixed by the platform) and no IPIs
 * (those go through the ACLINT, an IMSIC or SBI); `set_pending` and `send_ipi` are `error::unsupported_operation`.
 * A claimed interrupt is not forwarded again until it is completed: a handler that calls `defer_to_thread()` leaves
 * it claimed until `complete_deferred`.
 */

#include "irq_common.hpp"

#include "../../hw/irqc_ref.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>

namespace structo::arch::riscv {

/** @brief PLIC register map. */
namespace plic_regs {
inline constexpr std::uint64_t priority = 0x0;          ///< 4 bytes per source (source 0 reserved).
inline constexpr std::uint64_t pending = 0x1000;        ///< Bitmap, read-only.
inline constexpr std::uint64_t enable = 0x2000;         ///< Bitmap per context...
inline constexpr std::uint64_t enable_stride = 0x80;    ///< ... 0x80 apart.
inline constexpr std::uint64_t context = 0x20'0000;     ///< Per context...
inline constexpr std::uint64_t context_stride = 0x1000; ///< ... 4 KiB apart:
inline constexpr std::uint64_t threshold = 0x0;         ///< Priority threshold.
inline constexpr std::uint64_t claim = 0x4;             ///< Read: claim; write: complete.
inline constexpr std::uint32_t max_sources = 1023;
inline constexpr std::uint32_t max_contexts = 15872;
} // namespace plic_regs

/** @brief One PLIC context, from the devicetree's `interrupts-extended` (index = context number). */
struct plic_context {
  static constexpr std::uint32_t absent = 0xFFFF'FFFFu; ///< A context wired to nothing (`<0xffffffff>`).
  std::uint32_t hart = absent;
  irq::privilege level = irq::privilege::supervisor;
};

/** @brief What `plic::probe` found. */
struct plic_info {
  std::uint32_t sources = 0;      ///< The highest implemented source (sources are 1 .. sources).
  std::uint32_t max_priority = 0; ///< The highest priority a source can have (priorities are 1 .. max_priority).
};

/** @brief How `plic::try_init` sets the PLIC up. */
struct plic_config {
  irq::privilege level = irq::privilege::supervisor; ///< The level of the contexts the driver uses.
  /** Zero every source's priority (none is delivered until set up) and clear the enables of every context of
   * the driver's level. False for a second driver, or a level that does not own the PLIC. */
  bool init_controller = true;
};

/** @brief The caller's storage: lines for identities 0 .. `plic_info::sources`, and the context table. */
struct RELOCO_POINTER plic_storage {
  reloco::span<irq::line> lines;
  reloco::span<const plic_context> contexts;
};

/** @brief RISC-V PLIC driver (see the @file docs). */
template <typename Sync = irq::native_sync, typename Hart = irq::single_hart> class plic {
public:
  plic(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t base) noexcept : regs_(regs, base) {}

  plic(const plic &) = delete;
  plic &operator=(const plic &) = delete;
  plic(plic &&) = delete;
  plic &operator=(plic &&) = delete;

  /**
   * @brief Finds the implemented sources (a source's priority register keeps a written value; an unimplemented
   * one reads 0) up to @p ndev (the devicetree's `riscv,ndev`), and the priority bits. Before `try_init`: it
   * writes priorities, and puts back what it found.
   */
  [[nodiscard]] reloco::result<plic_info> probe(std::uint32_t ndev = plic_regs::max_sources) noexcept {
    plic_info info;
    if (ndev > plic_regs::max_sources)
      ndev = plic_regs::max_sources;
    for (std::uint32_t id = 1; id <= ndev; ++id) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, regs_.read(priority_reg(id)));
      RELOCO_RETURN_IF_ERROR(regs_.write(priority_reg(id), 0xFFFF'FFFFu));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t max, regs_.read(priority_reg(id)));
      RELOCO_RETURN_IF_ERROR(regs_.write(priority_reg(id), old));
      if (max != 0) {
        info.sources = id;
        info.max_priority = max;
      }
    }
    if (info.sources == 0)
      return reloco::unexpected(reloco::error::not_found);
    return info;
  }

  /** @brief Probes, binds @p storage and sets the PLIC up (see `plic_config`), then the calling hart's context. */
  [[nodiscard]] reloco::result<void> try_init(const plic_config &cfg,
                                              plic_storage storage RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                              std::uint32_t ndev = plic_regs::max_sources) noexcept {
    if (storage.contexts.size() > plic_regs::max_contexts)
      return reloco::unexpected(reloco::error::invalid_argument);
    cfg_ = cfg;
    RELOCO_ASSIGN_OR_RETURN(info_, probe(ndev));
    contexts_ = storage.contexts;
    table_.bind(storage.lines, info_.sources);
    initialized_ = true;
    if (cfg.init_controller) {
      for (std::uint32_t id = 1; id <= info_.sources; ++id)
        RELOCO_RETURN_IF_ERROR(regs_.write(priority_reg(id), 0));
      for (std::uint32_t c = 0; c < contexts_.size(); ++c)
        if (contexts_[c].hart != plic_context::absent && contexts_[c].level == cfg_.level)
          RELOCO_RETURN_IF_ERROR(clear_enables(c));
    }
    return try_init_hart();
  }

  /** @brief The calling hart (after `try_init` on the boot hart): its context, no source enabled, threshold 0. */
  [[nodiscard]] reloco::result<void> try_init_hart() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, current_context());
    RELOCO_RETURN_IF_ERROR(clear_enables(c));
    return regs_.write(context_reg(c, plic_regs::threshold), 0);
  }
  /** @brief Stops delivery to the calling hart (threshold at the maximum), before it goes offline. */
  [[nodiscard]] reloco::result<void> try_disable_hart() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, current_context());
    return regs_.write(context_reg(c, plic_regs::threshold), info_.max_priority);
  }

  [[nodiscard]] const plic_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const plic_info &info() const && = delete;
  [[nodiscard]] irq::privilege level() const noexcept { return cfg_.level; }

  /** @brief The context of hart @p hart at the driver's level, or `error::not_found`. */
  [[nodiscard]] reloco::result<std::uint32_t> context_of(std::uint32_t hart) const noexcept {
    for (std::uint32_t c = 0; c < contexts_.size(); ++c)
      if (contexts_[c].hart == hart && contexts_[c].level == cfg_.level)
        return c;
    return reloco::unexpected(reloco::error::not_found);
  }

  // ------------------------------------------------------------------
  // Per source
  // ------------------------------------------------------------------

  /** @brief Enables (or disables) source @p id in its target hart's context. */
  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t id, bool enabled) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, context_of(target_of(src)));
    return set_enable_bit(c, id, enabled);
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t id) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, context_of(target_of(src)));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t w, regs_.read(enable_reg(c, id)));
    return (w & irq::detail::bit_of(id)) != 0;
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t id) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t w, regs_.read(plic_regs::pending + irq::detail::word_of(id) * 4));
    return (w & irq::detail::bit_of(id)) != 0;
  }
  /** @brief The PLIC's pending bits are read-only: `error::unsupported_operation`. */
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t, bool) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  /** @brief Priority 1 .. `max_priority` (higher wins); 0 means never delivered. */
  [[nodiscard]] reloco::result<void> set_priority(std::uint32_t id, std::uint32_t priority) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (priority > info_.max_priority)
      return reloco::unexpected(reloco::error::out_of_range);
    return regs_.write(priority_reg(id), priority);
  }
  [[nodiscard]] reloco::result<std::uint32_t> priority(std::uint32_t id) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    return regs_.read(priority_reg(id));
  }
  /** @brief The platform fixes each gateway's trigger: any active-high request is accepted, as is `conform`; an
   * active-low one is `error::invalid_argument` (the PLIC cannot invert a line). */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t id, hw::irq_config cfg) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (cfg.polarity == hw::irq_polarity::active_low)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }
  /** @brief Routes source @p id to hart @p hart: its enable moves to that hart's context. */
  [[nodiscard]] reloco::result<void> set_target(std::uint32_t id, std::uint32_t hart) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t to, context_of(hart));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t from, context_of(target_of(src)));
    if (from != to) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t w, regs_.read(enable_reg(from, id)));
      if ((w & irq::detail::bit_of(id)) != 0) {
        RELOCO_RETURN_IF_ERROR(set_enable_bit(from, id, false));
        RELOCO_RETURN_IF_ERROR(set_enable_bit(to, id, true));
      }
    }
    src.set_target_cpu(hart);
    return {};
  }
  [[nodiscard]] reloco::result<void> route_to_current(std::uint32_t id) noexcept {
    return set_target(id, Hart::current());
  }
  /** @brief Gives a source with priority 0 (never delivered) priority 1. */
  [[nodiscard]] reloco::result<void> claim(std::uint32_t id) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t p, priority(id));
    return p == 0 ? set_priority(id, 1) : reloco::result<void>{};
  }

  /** @brief Interrupts at or below @p threshold are not delivered to the calling hart. */
  [[nodiscard]] reloco::result<void> set_threshold(std::uint32_t threshold) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, current_context());
    return regs_.write(context_reg(c, plic_regs::threshold), threshold);
  }

  // ------------------------------------------------------------------
  // Taking interrupts
  // ------------------------------------------------------------------

  /** @brief Claims the calling hart's highest-priority pending interrupt (0: none). */
  [[nodiscard]] reloco::result<std::uint32_t> claim_next() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, current_context());
    return regs_.read(context_reg(c, plic_regs::claim));
  }
  /** @brief Completes source @p id in the calling hart's context. */
  [[nodiscard]] reloco::result<void> complete(std::uint32_t id) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, current_context());
    return regs_.write(context_reg(c, plic_regs::claim), id);
  }

  /** @brief Claims, handles and completes interrupts until none is pending; for the external interrupt trap. */
  irq::dispatch_result dispatch() noexcept {
    irq::dispatch_result r;
    const auto c = current_context();
    if (!c)
      return r;
    for (;;) {
      const auto claimed = regs_.read(context_reg(*c, plic_regs::claim));
      if (!claimed || *claimed == 0)
        return r;
      const std::uint32_t id = *claimed;
      deferred_ = false;
      if (table_.dispatch(id)) {
        ++r.handled;
      } else {
        ++r.unhandled;
        // Complete first: the PLIC ignores the completion of a source not enabled for the context.
        (void)regs_.write(context_reg(*c, plic_regs::claim), id);
        (void)set_enable_bit(*c, id, false);
        if (const reloco::optional<const hw::irq_source &> src = table_.get(id))
          src->set_enabled(false);
        continue;
      }
      if (!deferred_)
        (void)regs_.write(context_reg(*c, plic_regs::claim), id);
    }
  }

  /** @brief From a handler `dispatch` called: leave the interrupt claimed (it cannot be forwarded again) until its
   * thread calls `complete_deferred`. */
  void defer_to_thread() noexcept { deferred_ = true; }
  /**
   * @brief The thread is done with @p id: completes it in its target's context (enabling it there for the
   * completion if it was masked: the PLIC ignores the completion of a source not enabled for the context), and
   * leaves it enabled if @p unmask, masked otherwise.
   */
  [[nodiscard]] reloco::result<void> complete_deferred(std::uint32_t id, bool unmask = true) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::irq_source &src, checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, context_of(target_of(src)));
    RELOCO_RETURN_IF_ERROR(set_enable_bit(c, id, true));
    RELOCO_RETURN_IF_ERROR(regs_.write(context_reg(c, plic_regs::claim), id));
    return unmask ? reloco::result<void>{} : set_enable_bit(c, id, false);
  }
  /** @brief For a caller's own claim loop handing @p id to a thread: masks it. */
  [[nodiscard]] reloco::result<void> mask_for_thread(std::uint32_t id) noexcept { return set_enabled(id, false); }

  // ------------------------------------------------------------------
  // Suspend, resume and hart hotplug (see irq_common.hpp)
  // ------------------------------------------------------------------

  /** @brief Words `save`/`restore` use: every priority, and every context of the driver's level. */
  [[nodiscard]] std::size_t context_words() const noexcept {
    return info_.sources + level_contexts() * (irq::detail::bitmap_words(info_.sources) + 1);
  }
  /** @brief Words `save_hart`/`restore_hart` use: the calling hart's context. */
  [[nodiscard]] std::size_t hart_context_words() const noexcept { return irq::detail::bitmap_words(info_.sources) + 1; }

  /** @brief System suspend: saves the priorities and the driver level's contexts into @p words. */
  [[nodiscard]] reloco::result<void> save(reloco::span<std::uint32_t> words) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    irq::detail::context_cursor<std::uint32_t> cur(words);
    for (std::uint32_t id = 1; id <= info_.sources; ++id)
      RELOCO_RETURN_IF_ERROR(copy_out(priority_reg(id), cur));
    for (std::uint32_t c = 0; c < contexts_.size(); ++c)
      if (uses(c))
        RELOCO_RETURN_IF_ERROR(save_context(c, cur));
    return {};
  }
  /** @brief Resume: writes back what `save` saved. */
  [[nodiscard]] reloco::result<void> restore(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    irq::detail::context_cursor<const std::uint32_t> cur(words);
    for (std::uint32_t id = 1; id <= info_.sources; ++id)
      RELOCO_RETURN_IF_ERROR(copy_in(priority_reg(id), cur));
    for (std::uint32_t c = 0; c < contexts_.size(); ++c)
      if (uses(c))
        RELOCO_RETURN_IF_ERROR(restore_context(c, cur));
    return {};
  }
  /** @brief Hart going offline: saves its context; follow with `try_disable_hart`. */
  [[nodiscard]] reloco::result<void> save_hart(reloco::span<std::uint32_t> words) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, current_context());
    irq::detail::context_cursor<std::uint32_t> cur(words);
    return save_context(c, cur);
  }
  /** @brief Hart back online, on that hart: writes back its context. */
  [[nodiscard]] reloco::result<void> restore_hart(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, current_context());
    irq::detail::context_cursor<const std::uint32_t> cur(words);
    return restore_context(c, cur);
  }

  // ------------------------------------------------------------------
  // irqc_ref
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t id) & noexcept {
    return table_.try_get(id);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t) && = delete;
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> msi_source(std::uint32_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  [[nodiscard]] hw::irqc_capabilities capabilities() const noexcept {
    hw::irqc_capabilities caps;
    caps.max_sources = table_.highest();
    caps.supports_fdt_mapping = true;
    caps.supports_gsi_mapping = true;
    caps.supports_affinity = true;
    return caps;
  }

private:
  [[nodiscard]] static constexpr std::uint64_t priority_reg(std::uint32_t id) noexcept {
    return plic_regs::priority + std::uint64_t{id} * 4;
  }
  [[nodiscard]] static constexpr std::uint64_t enable_reg(std::uint32_t c, std::uint32_t id) noexcept {
    return plic_regs::enable + std::uint64_t{c} * plic_regs::enable_stride +
           std::uint64_t{irq::detail::word_of(id)} * 4;
  }
  [[nodiscard]] static constexpr std::uint64_t context_reg(std::uint32_t c, std::uint64_t reg) noexcept {
    return plic_regs::context + std::uint64_t{c} * plic_regs::context_stride + reg;
  }
  [[nodiscard]] static std::uint32_t target_of(const hw::irq_source &src) noexcept {
    return static_cast<std::uint32_t>(src.target_cpu());
  }

  [[nodiscard]] reloco::result<void> ready() const noexcept {
    return initialized_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::invalid_argument);
  }
  [[nodiscard]] reloco::result<const hw::irq_source &> checked(std::uint32_t id) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    const reloco::optional<const hw::irq_source &> src = table_.get(id);
    if (!src)
      return reloco::unexpected(reloco::error::out_of_range);
    return *src;
  }
  [[nodiscard]] reloco::result<std::uint32_t> current_context() const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    return context_of(Hart::current());
  }
  [[nodiscard]] bool uses(std::uint32_t c) const noexcept {
    return contexts_[c].hart != plic_context::absent && contexts_[c].level == cfg_.level;
  }
  [[nodiscard]] std::size_t level_contexts() const noexcept {
    std::size_t n = 0;
    for (std::uint32_t c = 0; c < contexts_.size(); ++c)
      n += uses(c) ? 1 : 0;
    return n;
  }

  [[nodiscard]] reloco::result<void> set_enable_bit(std::uint32_t c, std::uint32_t id, bool on) noexcept {
    const std::uint32_t bit = irq::detail::bit_of(id);
    return regs_.modify(enable_reg(c, id), on ? 0 : bit, on ? bit : 0);
  }
  [[nodiscard]] reloco::result<void> clear_enables(std::uint32_t c) noexcept {
    for (std::uint32_t w = 0; w < irq::detail::bitmap_words(info_.sources); ++w)
      RELOCO_RETURN_IF_ERROR(regs_.write(enable_reg(c, w * 32), 0));
    return {};
  }

  [[nodiscard]] reloco::result<void> copy_out(std::uint64_t reg,
                                              irq::detail::context_cursor<std::uint32_t> &cur) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.read(reg));
    return cur.put(v);
  }
  [[nodiscard]] reloco::result<void> copy_in(std::uint64_t reg,
                                             irq::detail::context_cursor<const std::uint32_t> &cur) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, cur.get());
    return regs_.write(reg, v);
  }
  [[nodiscard]] reloco::result<void> save_context(std::uint32_t c,
                                                  irq::detail::context_cursor<std::uint32_t> &cur) noexcept {
    for (std::uint32_t w = 0; w < irq::detail::bitmap_words(info_.sources); ++w)
      RELOCO_RETURN_IF_ERROR(copy_out(enable_reg(c, w * 32), cur));
    return copy_out(context_reg(c, plic_regs::threshold), cur);
  }
  [[nodiscard]] reloco::result<void> restore_context(std::uint32_t c,
                                                     irq::detail::context_cursor<const std::uint32_t> &cur) noexcept {
    for (std::uint32_t w = 0; w < irq::detail::bitmap_words(info_.sources); ++w)
      RELOCO_RETURN_IF_ERROR(copy_in(enable_reg(c, w * 32), cur));
    return copy_in(context_reg(c, plic_regs::threshold), cur);
  }

  irq::detail::regs32 regs_;
  plic_config cfg_{};
  plic_info info_{};
  reloco::span<const plic_context> contexts_{};
  irq::detail::line_table table_;
  bool initialized_ = false;
  bool deferred_ = false;
};

} // namespace structo::arch::riscv

template <typename Sync, typename Hart>
struct structo::hw::irqc_traits<structo::arch::riscv::plic<Sync, Hart>>
    : structo::arch::riscv::irq::detail::irqc_glue<structo::arch::riscv::plic<Sync, Hart>> {};
