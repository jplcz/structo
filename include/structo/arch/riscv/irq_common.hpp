// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file irq_common.hpp
 * @brief What the RISC-V interrupt controller drivers share: `plic` (`plic.hpp`), the AIA's `aplic`
 * (`aplic.hpp`) and `imsic` (`imsic.hpp`).
 *
 * ## Privilege levels
 *
 * A RISC-V interrupt controller serves machine level (firmware, e.g. OpenSBI or a monitor) and supervisor level
 * (the kernel) separately, much as a GIC serves the Secure and the Non-secure world:
 *
 * - **PLIC**: each hart has a context per privilege level (`interrupts-extended` in the devicetree: external
 *   interrupt 11 for M, 9 for S). A driver is told its level and uses its harts' contexts of that level.
 * - **APLIC**: interrupt domains. The root domain is machine level; it delegates sources to child domains
 *   (normally one, at supervisor level). A driver is given one domain; `delegate` (or `irqc_ref`'s
 *   `assign_security_domain` with domain `n + 1` for child `n`, `0` to take a source back) hands sources down.
 * - **IMSIC**: one interrupt file per hart and level, reached through `miselect`/`mireg`/`mtopei` or
 *   `siselect`/`sireg`/`stopei` (the `CsrInterface` policy: `imsic_csr.hpp`).
 *
 * ## Storage
 *
 * The drivers have no capacity template parameters. `probe()` finds how many interrupt identities the hardware
 * implements, and the caller hands `try_init` one `irq::line` per identity (index = identity; index 0, which is
 * never an interrupt, included), plus what only the devicetree knows (which context or interrupt file belongs to
 * which hart).
 *
 * ## Harts
 *
 * CPU numbers (`assign_cpu`, `set_target`, `send_ipi` masks) are hart IDs. The drivers learn the calling hart from
 * the `Hart` policy: `irq::single_hart` (always 0), `irq::machine_hart` (`mhartid`, machine level only), or the
 * caller's own (supervisor level has no CSR for it: Linux keeps it in `tp`).
 *
 * ## Ending interrupts, and handing them to a thread
 *
 * `dispatch()` claims each pending interrupt, calls its handler and ends it. A handler that leaves the work to a
 * thread calls `defer_to_thread()`; the interrupt then stays masked (or, on the PLIC, claimed but not completed)
 * until `complete_deferred` (which `irqc_ref::post_ithread` calls). An interrupt claimed with no handler is masked,
 * so that a level-triggered source cannot keep the hart in `dispatch()`.
 *
 * ## Suspend, resume and CPU hotplug
 *
 * Each driver saves what power loss would erase into caller storage sized from what it probed: the controller's
 * shared state (`context_words()`, `save`, `restore`) for a system suspend, and one hart's (`hart_context_words()`,
 * `save_hart`, `restore_hart`) for a hart going offline; `try_disable_hart` stops delivery to the calling hart.
 */

#include "../../hw/irqc_ref.hpp"
#include "../../io_address.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>

namespace structo::arch::riscv {

namespace irq {

/** @brief One interrupt identity's source, in caller storage (see the @file docs). */
using line = reloco::optional<hw::irq_source>;

/** @brief The privilege level a driver serves. */
enum class privilege : std::uint8_t {
  machine,    ///< M-mode: firmware, a monitor, a bare-metal program.
  supervisor, ///< S-mode (HS-mode): the kernel.
};

/** @brief What `dispatch()` found: interrupts handled, and interrupts claimed with no handler (then masked). */
struct dispatch_result {
  std::uint32_t handled = 0;
  std::uint32_t unhandled = 0;
};

/** @brief A range of identities `imsic::dispatch` (`imsic.hpp`) hands to another driver (an APLIC in MSI mode). */
struct msi_forwarder {
  /// Handles an identity; false: nothing handled it. Borrows the driver the identities are handed to.
  reloco::optional<reloco::function_ref<bool(std::uint32_t id)>> handler{};
  std::uint32_t first = 0;
  std::uint32_t count = 0;

  [[nodiscard]] bool covers(std::uint32_t id) const noexcept {
    return handler.has_value() && id >= first && id - first < count;
  }
};

/** @brief A decoded devicetree interrupt specifier of a PLIC or APLIC. */
struct fdt_interrupt {
  std::uint32_t id = 0;
  hw::irq_config trigger{};
};

/**
 * @brief Decodes a PLIC (`#interrupt-cells = <1>`: the source) or APLIC (`<2>`: the source and Linux's
 * `IRQ_TYPE_*` flags, 1 rising edge, 2 falling edge, 4 high level, 8 low level, 0 left as it is) specifier.
 */
[[nodiscard]] inline reloco::result<fdt_interrupt> decode_fdt(reloco::span<const std::uint32_t> cells) noexcept {
  if (cells.size() == 0 || cells.size() > 2 || cells[0] == 0)
    return reloco::unexpected(reloco::error::invalid_argument);
  fdt_interrupt out;
  out.id = cells[0];
  if (cells.size() == 2) {
    switch (cells[1]) {
    case 0:
      break;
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
      return reloco::unexpected(reloco::error::invalid_argument);
    }
  }
  return out;
}

// ============================================================================
// Harts and barriers
// ============================================================================

/** @brief `Hart` policy for a single-hart system: the calling hart is always hart 0. */
struct single_hart {
  [[nodiscard]] static std::uint32_t current() noexcept { return 0; }
};

#if defined(__riscv)
/** @brief `Hart` policy for machine level: the calling hart is `mhartid`. */
struct machine_hart {
  [[nodiscard]] static std::uint32_t current() noexcept {
    unsigned long id;
    RELOCO_UNSAFE("a fence or a read of the hart id: no memory changes value") {
      asm volatile("csrr %0, mhartid" : "=r"(id));
    }
    return static_cast<std::uint32_t>(id);
  }
};
#endif

/** @brief The barriers the drivers issue, for the architecture being compiled for. */
struct native_sync {
  /** @brief Orders earlier memory writes before a following device write that interrupts another hart (an IPI
   * through an IMSIC), so that the other hart sees them. */
  static void before_ipi() noexcept {
#if defined(__riscv)
    RELOCO_UNSAFE("a fence or a read of the hart id: no memory changes value") {
      asm volatile("fence w, o" ::: "memory");
    }
#else
    RELOCO_UNSAFE("a compiler barrier: it only orders memory accesses, reading and writing none") {
      asm volatile("" ::: "memory");
    }
#endif
  }
  /** @brief Makes an earlier CSR write that changes interrupt delivery take effect before the next instruction. */
  static void after_csr() noexcept {
    RELOCO_UNSAFE("a compiler barrier: it only orders memory accesses, reading and writing none") {
      asm volatile("" ::: "memory");
    }
  }
};

namespace detail {

/** One device's 32-bit registers at @p base of an I/O space. */
class RELOCO_POINTER regs32 {
public:
  using space = io_space_ref<device_io_space>;

  constexpr regs32(space regs RELOCO_LIFETIMEBOUND, std::uint64_t base) noexcept : regs_(regs), base_(base) {}

  [[nodiscard]] reloco::result<std::uint32_t> read(std::uint64_t offset) const noexcept {
    return regs_.read(io_address<std::uint32_t, device_io_space>{base_ + offset});
  }
  [[nodiscard]] reloco::result<void> write(std::uint64_t offset, std::uint32_t value) const noexcept {
    return regs_.write(io_address<std::uint32_t, device_io_space>{base_ + offset}, value);
  }
  [[nodiscard]] reloco::result<void> modify(std::uint64_t offset, std::uint32_t clear,
                                            std::uint32_t set) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, read(offset));
    return write(offset, (old & ~clear) | set);
  }
  [[nodiscard]] constexpr std::uint64_t base() const noexcept { return base_; }

private:
  space regs_;
  std::uint64_t base_;
};

/** The word and bit of identity @p id in an array of 32-bit bitmaps. */
[[nodiscard]] constexpr std::uint32_t word_of(std::uint32_t id) noexcept { return id >> 5; }
[[nodiscard]] constexpr std::uint32_t bit_of(std::uint32_t id) noexcept { return std::uint32_t{1} << (id & 31); }
/** Words of a bitmap covering identities 0 .. @p highest. */
[[nodiscard]] constexpr std::uint32_t bitmap_words(std::uint32_t highest) noexcept { return (highest >> 5) + 1; }

/** Whether @p words (bitmask words, hart `i` in word `i / 64`) has hart @p hart set. */
[[nodiscard]] inline bool mask_has(reloco::span<const std::uint64_t> words, std::uint32_t hart) noexcept {
  const std::size_t w = hart >> 6;
  return w < words.size() && ((words[w] >> (hart & 63)) & 1u) != 0;
}

/** The caller's `irq::line` array, with one `irq_source` per identity (index = identity). */
class RELOCO_POINTER line_table {
public:
  line_table() noexcept = default;
  line_table(const line_table &) = delete;
  line_table &operator=(const line_table &) = delete;

  /** Constructs a fresh source in every slot of @p storage; identities 1 .. @p highest are the hardware's. */
  void bind(reloco::span<line> storage RELOCO_LIFETIME_CAPTURE_BY_THIS, std::uint32_t highest) noexcept {
    lines_ = storage;
    highest_ = highest;
    for (std::uint32_t id = 0; id < lines_.size(); ++id) {
      lines_[id].reset();
      (void)lines_[id].emplace(id);
    }
  }

  /** The highest identity with a source (the hardware's, bounded by the storage). */
  [[nodiscard]] std::uint32_t highest() const noexcept {
    return lines_.size() == 0 ? 0
                              : (highest_ < lines_.size() ? highest_ : static_cast<std::uint32_t>(lines_.size() - 1));
  }

  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>>
  try_get(std::uint32_t id) const & noexcept RELOCO_LIFETIMEBOUND {
    const reloco::optional<const hw::irq_source &> src = find(id);
    if (!src)
      return reloco::unexpected(reloco::error::not_found);
    return std::ref(*src);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> try_get(std::uint32_t) const && = delete;

  /** The source of @p id, if it has one. */
  [[nodiscard]] reloco::optional<const hw::irq_source &> get(std::uint32_t id) const noexcept RELOCO_LIFETIMEBOUND {
    return find(id);
  }

  /** Calls the handler of @p id; false if it has none or no source. */
  bool dispatch(std::uint32_t id) const noexcept {
    const reloco::optional<const hw::irq_source &> src = find(id);
    if (!src || !src->has_handler())
      return false;
    src->dispatch();
    return true;
  }

private:
  [[nodiscard]] reloco::optional<const hw::irq_source &> find(std::uint32_t id) const noexcept RELOCO_LIFETIMEBOUND {
    if (id == 0 || id > highest() || !lines_[id])
      return {};
    return *lines_[id];
  }

  reloco::span<line> lines_{};
  std::uint32_t highest_ = 0;
};

/** A bounds-checked cursor over caller storage holding a saved context: `error::capacity_exceeded` past its end. */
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

/**
 * `irqc_traits` for a RISC-V interrupt controller driver, written against the members the drivers provide:
 * `source`, `msi_source`, `set_enabled`, `set_trigger`, `claim`, `route_to_current`, `set_target`,
 * `mask_for_thread`, `complete_deferred` and `capabilities`.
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
  /** Disables the source, sets its trigger, claims it for the driver (priority, delivery), routes it to the
   * calling hart, registers the handler and enables it. */
  static reloco::result<void>
  setup_intr(Driver &d, const hw::irq_source &src, hw::irq_config cfg,
             reloco::function_ref<void(const hw::irq_source &)> handler RELOCO_LIFETIME_CAPTURE_BY(src)) noexcept {
    const std::uint32_t id = src.irq();
    RELOCO_RETURN_IF_ERROR(disable_intr(d, src));
    RELOCO_RETURN_IF_ERROR(d.set_trigger(id, cfg));
    RELOCO_RETURN_IF_ERROR(d.claim(id));
    RELOCO_RETURN_IF_ERROR(d.route_to_current(id));
    src.set_config(cfg);
    src.set_handler(handler);
    return enable_intr(d, src);
  }
  static reloco::result<void> teardown_intr(Driver &d, const hw::irq_source &src) noexcept {
    RELOCO_RETURN_IF_ERROR(disable_intr(d, src));
    src.clear_handler();
    return {};
  }
  /** Resolves a devicetree specifier (recording its trigger), a flat identity (`gsi`), or an MSI vector (`msi`:
   * the driver's `msi_source`). */
  static reloco::result<std::reference_wrapper<const hw::irq_source>> map_intr(Driver &d,
                                                                               const hw::irq_map_data &data) noexcept {
    switch (data.kind) {
    case hw::irq_map_kind::fdt: {
      RELOCO_ASSIGN_OR_RETURN(const fdt_interrupt fi, decode_fdt(reloco::span<const std::uint32_t>(
                                                          data.fdt_cells.data(), data.fdt_cell_count)));
      RELOCO_ASSIGN_OR_RETURN(const std::reference_wrapper<const hw::irq_source> src, d.source(fi.id));
      if (fi.trigger.trigger != hw::irq_trigger::conform)
        src.get().set_config(fi.trigger);
      return src;
    }
    case hw::irq_map_kind::gsi:
      return d.source(data.gsi);
    case hw::irq_map_kind::msi:
      return d.msi_source(data.msi_vector);
    }
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> assign_cpu(Driver &d, const hw::irq_source &src, std::size_t cpu) noexcept {
    if (cpu > 0xFFFF'FFFFu)
      return reloco::unexpected(reloco::error::out_of_range);
    return d.set_target(src.irq(), static_cast<std::uint32_t>(cpu));
  }
  /** Before the source's work is handed to a thread by a caller's own dispatch loop: masks it. */
  static reloco::result<void> pre_ithread(Driver &d, const hw::irq_source &src) noexcept {
    return d.mask_for_thread(src.irq());
  }
  /** The thread is done: ends the interrupt and unmasks it, unless it was disabled meanwhile. */
  static reloco::result<void> post_ithread(Driver &d, const hw::irq_source &src) noexcept {
    return d.complete_deferred(src.irq(), src.is_enabled());
  }
  /** Nothing: `dispatch()` ends every interrupt it claims. */
  static reloco::result<void> post_filter(Driver &, const hw::irq_source &) noexcept { return {}; }
  static reloco::result<hw::irqc_capabilities> capabilities(Driver &d) noexcept { return d.capabilities(); }
};

/** Converts an `irq_config` to an APLIC source mode (`sourcecfg.SM`); `conform` keeps @p current. */
[[nodiscard]] inline reloco::result<std::uint32_t> source_mode_of(hw::irq_config cfg, std::uint32_t current) noexcept {
  const bool low = cfg.polarity == hw::irq_polarity::active_low;
  switch (cfg.trigger) {
  case hw::irq_trigger::conform:
    if (current >= 4)
      return current;
    return reloco::unexpected(reloco::error::invalid_argument); // An inactive source needs a trigger.
  case hw::irq_trigger::edge:
    return low ? 5u : 4u;
  case hw::irq_trigger::level:
    return low ? 7u : 6u;
  }
  return reloco::unexpected(reloco::error::invalid_argument);
}

} // namespace detail

} // namespace irq

using irq::msi_forwarder;

} // namespace structo::arch::riscv
