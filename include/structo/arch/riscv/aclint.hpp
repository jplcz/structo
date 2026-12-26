// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file aclint.hpp
 * @brief Drivers for the RISC-V Advanced Core Local Interruptor (ACLINT) devices, which the older SiFive CLINT
 * combines at fixed offsets (`clint.hpp`):
 *
 * - `aclint_mtimer`: the MTIMER device, the free-running `mtime` counter and a `mtimecmp` compare register per hart.
 *   A `hw::timer_ref` backend (a one-shot or periodic timer of the calling hart, driven by its machine timer
 *   interrupt or polled), and a `hw::time_source_ref` / `hw::clock_ref` backend for `mtime`.
 * - `aclint_swi<Level>`: the MSWI (`aclint_mswi`: machine software interrupts, `msip`) or SSWI (`aclint_sswi`:
 *   supervisor software interrupts, `setssip`) device: one software interrupt per hart, multiplexed into up to 31
 *   IPI identities and adapted to `hw::irqc_ref` (`send_ipi`, one handler per identity, masking, deferral).
 *
 * @code
 * namespace riscv = structo::arch::riscv;
 * // QEMU virt with aclint=on: MSWI at 0x0200'0000, MTIMER at 0x0200'4000 (mtime at 0x0200'bff8).
 * structo::mmio_space_backend window(reinterpret_cast<void *>(0x0200'0000), 0x1'0000);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * static const std::uint32_t harts[] = {0, 1};          // interrupts-extended order: hart index -> hart ID
 *
 * static riscv::aclint_mtimer<riscv::irq::machine_hart> mtimer(regs, {0x4000, 0xbff8});
 * static riscv::aclint_timer_slot slots[2];
 * (void)mtimer.try_init({10'000'000}, {harts, slots}); // timebase-frequency
 * structo::hw::timer_ref timer(mtimer);
 * (void)timer.set_callback(tick);
 * (void)timer.start_periodic(reloco::duration::from_millis(1));
 * // Machine timer interrupt (mcause 7): mtimer.handle_interrupt();
 *
 * static riscv::aclint_mswi<riscv::irq::native_sync, riscv::irq::machine_hart> mswi(regs, 0);
 * static riscv::irq::line ipi_lines[1 + 4];
 * static riscv::aclint_ipi_word pending[2];
 * (void)mswi.try_init({4}, {ipi_lines, harts, pending}); // IPI identities 1 .. 4
 * structo::hw::irqc_ref ipis(mswi);
 * auto resched = ipis.map_intr(structo::hw::irq_map_data::from_gsi(1));
 * (void)ipis.setup_intr(*resched, {}, on_resched);
 * // Machine software interrupt (mcause 3): mswi.dispatch();
 * @endcode
 *
 * ## Harts
 *
 * The devices index their registers by the hart's position in the devicetree node's `interrupts-extended`, which
 * the caller passes as `harts` (position -> hart ID). Every other call names harts by ID; the calling hart is the
 * `Hart` policy's (`irq_common.hpp`).
 *
 * ## Privilege
 *
 * The MTIMER and the MSWI are machine-level devices: their interrupts are machine-level (`mip.MTIP`, `mip.MSIP`),
 * and firmware normally keeps them behind PMP. Supervisor level reads `mtime` through the `time` CSR and takes its
 * timer from SBI or the Sstc extension's `stimecmp`. The SSWI is the supervisor level's own device: writing a hart's
 * `setssip` sets its `mip.SSIP`, which the receiving hart clears through the `Csr` policy (`aclint_sip_csr`).
 *
 * ## Timer interrupts and the calling hart
 *
 * `aclint_mtimer`'s `timer_ref` operations act on the calling hart's `mtimecmp` and its slot of the caller's storage
 * (`is_per_cpu`): one driver serves every hart. Each operation first disarms the compare register and arms it last,
 * so a hart's own timer interrupt cannot see a half-updated slot. Enable `mie.MTIE` to have expiries delivered to
 * `handle_interrupt` (and the callback); without it, `try_wait`/`wait` poll `mtime` against the deadline.
 * A periodic timer is re-armed a period after its previous deadline; periods missed entirely are skipped.
 *
 * ## IPIs
 *
 * A software interrupt carries no number, so `send_ipi` first sets the identity's bit in the target hart's pending
 * word (`aclint_ipi_word`, caller storage, release ordering), then raises the hart's software interrupt. `dispatch`
 * on the target clears the interrupt, takes its whole pending word and calls each enabled identity's handler.
 * Masking (`disable_intr`) is for all harts; a masked identity stays pending and is raised again when it is
 * unmasked. An identity with no handler is masked; one whose handler calls `defer_to_thread` stays masked until
 * `post_ithread`.
 *
 * ## Suspend and hart hotplug
 *
 * - `aclint_mtimer`: `save_hart`/`restore_hart` keep the hart's `mtimecmp` (`try_disable_hart` disarms it);
 *   `save`/`restore` keep `mtime` and every `mtimecmp`. `restore` writes `mtime` back only if the counter was reset
 *   (it reads lower than the saved value), so it never runs backwards across a suspend.
 * - `aclint_swi`: `save_hart`/`restore_hart` keep whether the hart's software interrupt was raised, and raise it
 *   again on restore if it was, or if IPIs were sent to the hart while it was offline; `save`/`restore` keep the
 *   identities' masks.
 */

#include "irq_common.hpp"

#include "../../hw/clock_cycles.hpp"
#include "../../hw/clock_ref.hpp"
#include "../../hw/irqc_ref.hpp"
#include "../../hw/time_source_ref.hpp"
#include "../../hw/timer_ref.hpp"
#include "../../io_space_ref.hpp"

#include <reloco/duration.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace structo::arch::riscv {

/** @brief ACLINT and CLINT register layout. */
namespace aclint_regs {
/** One 32-bit `msip` (MSWI) or `setssip` (SSWI) register per hart index. */
inline constexpr std::uint64_t swi_stride = 4;
/** One 64-bit `mtimecmp` per hart index. */
inline constexpr std::uint64_t mtimecmp_stride = 8;
/** At most 4095 harts per device. */
inline constexpr std::uint32_t max_harts = 4095;
/** An MTIMER device with `mtime` in the same window: `mtime` after the `mtimecmp` array. */
inline constexpr std::uint64_t mtimer_mtime = 0x7FF8;
/** The SiFive CLINT: MSWI at 0, MTIMER compares at 0x4000, `mtime` at 0xBFF8. */
inline constexpr std::uint64_t clint_msip = 0x0;
inline constexpr std::uint64_t clint_mtimecmp = 0x4000;
inline constexpr std::uint64_t clint_mtime = 0xBFF8;
} // namespace aclint_regs

// ============================================================================
// MTIMER
// ============================================================================

/** @brief Where an MTIMER's registers are, as offsets in its I/O space (the devicetree node's two `reg` entries:
 * `mtime` first, then the `mtimecmp` array). */
struct aclint_mtimer_layout {
  std::uint64_t mtimecmp = 0;
  std::uint64_t mtime = aclint_regs::mtimer_mtime;

  /** An ACLINT MTIMER whose `mtime` follows its compares, at @p base. */
  [[nodiscard]] static constexpr aclint_mtimer_layout aclint(std::uint64_t base) noexcept {
    return {base, base + aclint_regs::mtimer_mtime};
  }
  /** The MTIMER part of a SiFive CLINT at @p base. */
  [[nodiscard]] static constexpr aclint_mtimer_layout clint(std::uint64_t base) noexcept {
    return {base + aclint_regs::clint_mtimecmp, base + aclint_regs::clint_mtime};
  }
};

/** @brief The timer state of one hart: caller storage, one per hart index. */
struct aclint_timer_slot {
  /** Absolute `mtime` of the next expiry while active. */
  std::uint64_t deadline = ~std::uint64_t{0};
  /** Period in ticks, periodic mode. */
  std::uint64_t period = 0;
  reloco::optional<reloco::function_ref<void()>> callback{};
  hw::timer_mode mode = hw::timer_mode::one_shot;
  bool active = false;
  bool expired = false;
};

struct aclint_mtimer_config {
  /** `mtime`'s frequency (`timebase-frequency` of `/cpus`). */
  std::uint64_t frequency_hz = 0;
  /** Disarm every hart's compare register (a machine-level owner at boot). */
  bool disarm_all = true;
};

struct aclint_mtimer_storage {
  /** Hart ID of each hart index (`interrupts-extended` order). */
  reloco::span<const std::uint32_t> harts;
  /** One slot per hart index. */
  reloco::span<aclint_timer_slot> slots;
};

/** @brief An ACLINT MTIMER (or a CLINT's): `mtime` and the harts' machine timers. See the file comment. */
template <typename Hart = irq::single_hart> class RELOCO_POINTER aclint_mtimer {
public:
  static constexpr std::uint64_t never = ~std::uint64_t{0};

  aclint_mtimer(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, aclint_mtimer_layout layout) noexcept
      : regs_(regs), layout_(layout) {}
  aclint_mtimer(const aclint_mtimer &) = delete;
  aclint_mtimer &operator=(const aclint_mtimer &) = delete;

  /** @brief Binds @p storage; `error::invalid_argument` without a frequency or harts, `capacity_exceeded` with
   * fewer slots than harts. */
  [[nodiscard]] reloco::result<void> try_init(const aclint_mtimer_config &cfg,
                                              aclint_mtimer_storage storage RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    if (cfg.frequency_hz == 0 || storage.harts.size() == 0 || storage.harts.size() > aclint_regs::max_harts)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (storage.slots.size() < storage.harts.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    cfg_ = cfg;
    harts_ = storage.harts;
    slots_ = storage.slots.first(storage.harts.size());
    for (aclint_timer_slot &s : slots_)
      s = aclint_timer_slot{};
    if (cfg.disarm_all)
      for (std::uint32_t i = 0; i < harts_.size(); ++i)
        RELOCO_RETURN_IF_ERROR(write_compare(i, never));
    initialized_ = true;
    return {};
  }

  [[nodiscard]] std::uint64_t frequency_hz() const noexcept { return cfg_.frequency_hz; }

  /** @brief `mtime`, read as two halves (high, low, high again until it did not change). */
  [[nodiscard]] reloco::result<std::uint64_t> now() const noexcept {
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, read(layout_.mtime + 4));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, read(layout_.mtime));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t again, read(layout_.mtime + 4));
      if (hi == again)
        return (std::uint64_t{hi} << 32) | lo;
    }
  }

  /** @brief Sets `mtime` (machine level; the low half is zeroed first so it cannot carry in between). */
  [[nodiscard]] reloco::result<void> set_time(std::uint64_t value) noexcept {
    RELOCO_RETURN_IF_ERROR(write(layout_.mtime, 0));
    RELOCO_RETURN_IF_ERROR(write(layout_.mtime + 4, static_cast<std::uint32_t>(value >> 32)));
    return write(layout_.mtime, static_cast<std::uint32_t>(value));
  }

  /** @brief The index of @p hart in the device; `error::not_found` if it has none. */
  [[nodiscard]] reloco::result<std::uint32_t> index_of(std::uint32_t hart) const noexcept {
    for (std::uint32_t i = 0; i < harts_.size(); ++i)
      if (harts_[i] == hart)
        return i;
    return reloco::unexpected(reloco::error::not_found);
  }

  /** @brief @p hart's raw `mtimecmp` (outside the timer interface: the slot is not changed). */
  [[nodiscard]] reloco::result<void> set_compare(std::uint32_t hart, std::uint64_t value) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, index_of(hart));
    return write_compare(i, value);
  }
  [[nodiscard]] reloco::result<std::uint64_t> compare(std::uint32_t hart) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, index_of(hart));
    return read_compare(i);
  }

  // ------------------------------------------------------------------
  // The calling hart's timer (hw::timer_ref)
  // ------------------------------------------------------------------

  /** @brief Arms the calling hart's timer for @p ticks of `mtime` (periodic: every @p ticks). */
  [[nodiscard]] reloco::result<void> start_ticks(hw::timer_mode mode, std::uint64_t ticks) noexcept {
    if (ticks == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    RELOCO_RETURN_IF_ERROR(write_compare(i, never));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t t, now());
    return arm(i, mode, ticks, t + ticks);
  }
  /** @brief Arms the calling hart's timer once, for `mtime` reaching @p deadline. */
  [[nodiscard]] reloco::result<void> start_at(std::uint64_t deadline) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    RELOCO_RETURN_IF_ERROR(write_compare(i, never));
    return arm(i, hw::timer_mode::one_shot, 0, deadline);
  }
  [[nodiscard]] reloco::result<void> try_start(hw::timer_mode mode, reloco::duration period) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const hw::cycles ticks, hw::checked_duration_to_cycles(period, cfg_.frequency_hz));
    return start_ticks(mode, ticks.raw());
  }

  [[nodiscard]] reloco::result<void> cancel() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    RELOCO_RETURN_IF_ERROR(write_compare(i, never));
    slots_[i].active = false;
    slots_[i].expired = false;
    return {};
  }

  [[nodiscard]] reloco::result<bool> is_active() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    return slots_[i].active;
  }

  /** @brief `error::try_again` until the timer has expired since the last call; polls `mtime` itself, so it works
   * with the timer interrupt masked too. */
  [[nodiscard]] reloco::result<void> try_wait() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    if (!slots_[i].expired && slots_[i].active) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t t, now());
      if (t >= slots_[i].deadline)
        RELOCO_RETURN_IF_ERROR(expire(i, t));
    }
    if (!slots_[i].expired)
      return reloco::unexpected(reloco::error::try_again);
    slots_[i].expired = false;
    return {};
  }

  /** @brief Ticks until the calling hart's next expiry (0 if due); `error::invalid_state` if not armed. */
  [[nodiscard]] reloco::result<std::uint64_t> remaining_ticks() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    if (!slots_[i].active)
      return reloco::unexpected(reloco::error::invalid_state);
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t t, now());
    return t >= slots_[i].deadline ? 0 : slots_[i].deadline - t;
  }
  [[nodiscard]] reloco::result<reloco::duration> remaining() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t ticks, remaining_ticks());
    return hw::checked_cycles_to_duration(hw::cycles{ticks}, cfg_.frequency_hz);
  }

  [[nodiscard]] reloco::result<void>
  set_callback(reloco::function_ref<void()> cb RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    slots_[i].callback = cb;
    return {};
  }
  [[nodiscard]] reloco::result<void> clear_callback() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    slots_[i].callback.reset();
    return {};
  }

  /**
   * @brief From the calling hart's machine timer interrupt (`mcause` 7): if its timer is due, re-arms it (periodic)
   * or disarms it (one-shot, which clears `mip.MTIP`), marks it expired and calls the callback. False if the timer
   * was not due; the compare register is then rewritten from the slot (its deadline, or disarmed if the timer is not
   * armed through this driver), so an interrupt caused by a raw `set_compare` stops.
   */
  bool handle_interrupt() noexcept {
    const auto i = current_index();
    if (!i)
      return false;
    const auto t = now();
    if (!t)
      return false;
    aclint_timer_slot &s = slots_[*i];
    if (!s.active) {
      (void)write_compare(*i, never);
      return false;
    }
    if (*t < s.deadline) {
      (void)write_compare(*i, s.deadline); // The compare register was changed under the driver: put it back.
      return false;
    }
    return static_cast<bool>(expire(*i, *t));
  }

  [[nodiscard]] hw::timer_capabilities capabilities() const noexcept {
    hw::timer_capabilities caps;
    caps.supports_one_shot = true;
    caps.supports_periodic = true;
    caps.is_per_cpu = true;
    caps.supports_callback = true;
    caps.clock_hz = cfg_.frequency_hz;
    if (cfg_.frequency_hz != 0) {
      const auto tick = hw::checked_cycles_to_duration(hw::cycles{1}, cfg_.frequency_hz);
      if (tick) {
        caps.min_period = *tick;
        caps.resolution = *tick;
      }
    }
    return caps; // max_period: none short of mtime's 64 bits.
  }

  // ------------------------------------------------------------------
  // Hart hotplug and suspend
  // ------------------------------------------------------------------

  [[nodiscard]] static constexpr std::size_t hart_context_words() noexcept { return 2; }
  /** @brief Saves the calling hart's `mtimecmp` (its slot stays in memory). */
  [[nodiscard]] reloco::result<void> save_hart(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    irq::detail::context_cursor<std::uint32_t> out(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t cmp, read_compare(i));
    RELOCO_RETURN_IF_ERROR(out.put(static_cast<std::uint32_t>(cmp)));
    return out.put(static_cast<std::uint32_t>(cmp >> 32));
  }
  /** @brief Disarms the calling hart's compare register before it goes offline. */
  [[nodiscard]] reloco::result<void> try_disable_hart() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    return write_compare(i, never);
  }
  /** @brief Restores the calling hart's `mtimecmp`: a deadline that passed meanwhile interrupts at once. */
  [[nodiscard]] reloco::result<void> restore_hart(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    irq::detail::context_cursor<const std::uint32_t> in(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, in.get());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, in.get());
    return write_compare(i, (std::uint64_t{hi} << 32) | lo);
  }

  [[nodiscard]] std::size_t context_words() const noexcept { return 2 + 2 * harts_.size(); }
  /** @brief Saves `mtime` and every hart's `mtimecmp`. */
  [[nodiscard]] reloco::result<void> save(reloco::span<std::uint32_t> words) const noexcept {
    irq::detail::context_cursor<std::uint32_t> out(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t t, now());
    RELOCO_RETURN_IF_ERROR(out.put(static_cast<std::uint32_t>(t)));
    RELOCO_RETURN_IF_ERROR(out.put(static_cast<std::uint32_t>(t >> 32)));
    for (std::uint32_t i = 0; i < harts_.size(); ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t cmp, read_compare(i));
      RELOCO_RETURN_IF_ERROR(out.put(static_cast<std::uint32_t>(cmp)));
      RELOCO_RETURN_IF_ERROR(out.put(static_cast<std::uint32_t>(cmp >> 32)));
    }
    return {};
  }
  /** @brief Restores every `mtimecmp`, and `mtime` if it reads lower than saved (the counter lost its state). */
  [[nodiscard]] reloco::result<void> restore(reloco::span<const std::uint32_t> words) noexcept {
    irq::detail::context_cursor<const std::uint32_t> in(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t tlo, in.get());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t thi, in.get());
    const std::uint64_t saved = (std::uint64_t{thi} << 32) | tlo;
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t t, now());
    if (t < saved)
      RELOCO_RETURN_IF_ERROR(set_time(saved));
    for (std::uint32_t i = 0; i < harts_.size(); ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, in.get());
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, in.get());
      RELOCO_RETURN_IF_ERROR(write_compare(i, (std::uint64_t{hi} << 32) | lo));
    }
    return {};
  }

private:
  [[nodiscard]] reloco::result<std::uint32_t> read(std::uint64_t offset) const noexcept {
    return regs_.read(io_address<std::uint32_t, device_io_space>{offset});
  }
  [[nodiscard]] reloco::result<void> write(std::uint64_t offset, std::uint32_t value) const noexcept {
    return regs_.write(io_address<std::uint32_t, device_io_space>{offset}, value);
  }
  [[nodiscard]] std::uint64_t compare_offset(std::uint32_t index) const noexcept {
    return layout_.mtimecmp + aclint_regs::mtimecmp_stride * index;
  }
  /** The spec's sequence for 32-bit writes: no intermediate value lies below both the old and the new compare. */
  [[nodiscard]] reloco::result<void> write_compare(std::uint32_t index, std::uint64_t value) const noexcept {
    const std::uint64_t at = compare_offset(index);
    RELOCO_RETURN_IF_ERROR(write(at, 0xFFFF'FFFFu));
    RELOCO_RETURN_IF_ERROR(write(at + 4, static_cast<std::uint32_t>(value >> 32)));
    return write(at, static_cast<std::uint32_t>(value));
  }
  [[nodiscard]] reloco::result<std::uint64_t> read_compare(std::uint32_t index) const noexcept {
    const std::uint64_t at = compare_offset(index);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t lo, read(at));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t hi, read(at + 4));
    return (std::uint64_t{hi} << 32) | lo;
  }
  [[nodiscard]] reloco::result<std::uint32_t> current_index() const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_state);
    return index_of(Hart::current());
  }
  /** Fills the slot, then arms the compare register (disarmed by the caller). */
  [[nodiscard]] reloco::result<void> arm(std::uint32_t i, hw::timer_mode mode, std::uint64_t period,
                                         std::uint64_t deadline) noexcept {
    aclint_timer_slot &s = slots_[i];
    s.mode = mode;
    s.period = period;
    s.deadline = deadline;
    s.expired = false;
    s.active = true;
    return write_compare(i, deadline);
  }
  /** The timer of index @p i is due at @p t. */
  [[nodiscard]] reloco::result<void> expire(std::uint32_t i, std::uint64_t t) noexcept {
    aclint_timer_slot &s = slots_[i];
    if (s.mode == hw::timer_mode::periodic) {
      s.deadline += s.period;
      if (s.deadline <= t)
        s.deadline = t + s.period; // Missed whole periods: skipped.
      RELOCO_RETURN_IF_ERROR(write_compare(i, s.deadline));
    } else {
      s.active = false;
      RELOCO_RETURN_IF_ERROR(write_compare(i, never));
    }
    s.expired = true;
    if (s.callback)
      (*s.callback)();
    return {};
  }

  io_space_ref<device_io_space> regs_;
  aclint_mtimer_layout layout_;
  aclint_mtimer_config cfg_{};
  reloco::span<const std::uint32_t> harts_{};
  reloco::span<aclint_timer_slot> slots_{};
  bool initialized_ = false;
};

// ============================================================================
// MSWI / SSWI
// ============================================================================

/** @brief A hart's pending IPI identities (bit n = identity n): caller storage, one per hart index. */
using aclint_ipi_word = std::atomic<std::uint32_t>;

/** @brief `Csr` policy of `aclint_sswi`: clears and reads the calling hart's `sip.SSIP` (supervisor level). */
struct aclint_sip_csr {
  static constexpr unsigned long ssip = 1ul << 1;
  static void clear_ssip() noexcept {
#if defined(__riscv)
    asm volatile("csrc sip, %0" ::"r"(ssip) : "memory");
#endif
  }
  [[nodiscard]] static bool ssip_pending() noexcept {
#if defined(__riscv)
    unsigned long v;
    asm volatile("csrr %0, sip" : "=r"(v)::"memory");
    return (v & ssip) != 0;
#else
    return false;
#endif
  }
};

struct aclint_swi_config {
  /** IPI identities 1 .. `ipis` (at most 31). */
  std::uint32_t ipis = 8;
};

struct aclint_swi_storage {
  /** One `irq::line` per identity, index 0 included: `ipis + 1`. */
  reloco::span<irq::line> lines;
  /** Hart ID of each hart index (`interrupts-extended` order). */
  reloco::span<const std::uint32_t> harts;
  /** One pending word per hart index. */
  reloco::span<aclint_ipi_word> pending;
};

/** @brief An ACLINT MSWI (@p Level machine) or SSWI (@p Level supervisor) device, or a CLINT's MSWI part, as an
 * IPI controller. See the file comment. */
template <irq::privilege Level, typename Sync = irq::native_sync, typename Hart = irq::single_hart,
          typename Csr = aclint_sip_csr>
class RELOCO_POINTER aclint_swi {
public:
  static constexpr std::uint32_t max_ipis = 31;

  aclint_swi(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t base, Csr csr = {}) noexcept
      : regs_(regs, base), csr_(csr) {}
  aclint_swi(const aclint_swi &) = delete;
  aclint_swi &operator=(const aclint_swi &) = delete;

  /** @brief Binds @p storage, all identities masked and nothing pending; each hart then calls `try_init_hart`. */
  [[nodiscard]] reloco::result<void> try_init(const aclint_swi_config &cfg,
                                              aclint_swi_storage storage RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    if (cfg.ipis == 0 || cfg.ipis > max_ipis || storage.harts.size() == 0 ||
        storage.harts.size() > aclint_regs::max_harts)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (storage.lines.size() < std::size_t{cfg.ipis} + 1 || storage.pending.size() < storage.harts.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    cfg_ = cfg;
    harts_ = storage.harts;
    pending_ = storage.pending.first(storage.harts.size());
    for (aclint_ipi_word &w : pending_)
      w.store(0, std::memory_order_relaxed);
    enabled_.store(0, std::memory_order_relaxed);
    table_.bind(storage.lines.first(std::size_t{cfg.ipis} + 1), cfg.ipis);
    initialized_ = true;
    return try_init_hart();
  }
  /** @brief Clears the calling hart's software interrupt. */
  [[nodiscard]] reloco::result<void> try_init_hart() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    pending_[i].store(0, std::memory_order_relaxed);
    return acknowledge(i);
  }

  [[nodiscard]] reloco::result<std::uint32_t> index_of(std::uint32_t hart) const noexcept {
    for (std::uint32_t i = 0; i < harts_.size(); ++i)
      if (harts_[i] == hart)
        return i;
    return reloco::unexpected(reloco::error::not_found);
  }

  /** @brief Raises @p hart's software interrupt, with no identity (what `send_ipi` does after setting one). */
  [[nodiscard]] reloco::result<void> raise(std::uint32_t hart) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, index_of(hart));
    return raise_index(i);
  }

  /** @brief Pends identity @p id on @p hart and interrupts it. */
  [[nodiscard]] reloco::result<void> send_to(std::uint32_t hart, std::uint32_t id) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, index_of(hart));
    pending_[i].fetch_or(irq::detail::bit_of(id), std::memory_order_release);
    return raise_index(i);
  }
  /** @brief Pends identity @p id on every hart of @p targets (bit = hart ID) that this device has. */
  [[nodiscard]] reloco::result<void> send_ipi(std::uint32_t id, reloco::span<const std::uint64_t> targets,
                                              hw::irq_security_domain domain = {}) noexcept {
    if (domain.value() != 0)
      return reloco::unexpected(reloco::error::permission_denied);
    RELOCO_RETURN_IF_ERROR(checked(id));
    for (const std::uint32_t hart : harts_)
      if (irq::detail::mask_has(targets, hart))
        RELOCO_RETURN_IF_ERROR(send_to(hart, id));
    return {};
  }

  // ------------------------------------------------------------------
  // Per identity (masks are for every hart; pending is the calling hart's)
  // ------------------------------------------------------------------

  /** @brief Unmasking raises every hart that has @p id pending. */
  [[nodiscard]] reloco::result<void> set_enabled(std::uint32_t id, bool on) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    const std::uint32_t b = irq::detail::bit_of(id);
    if (!on) {
      enabled_.fetch_and(~b, std::memory_order_acq_rel);
      return {};
    }
    enabled_.fetch_or(b, std::memory_order_acq_rel);
    for (std::uint32_t i = 0; i < pending_.size(); ++i)
      if ((pending_[i].load(std::memory_order_acquire) & b) != 0)
        RELOCO_RETURN_IF_ERROR(raise_index(i));
    return {};
  }
  [[nodiscard]] reloco::result<bool> enabled(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    return (enabled_.load(std::memory_order_acquire) & irq::detail::bit_of(id)) != 0;
  }
  /** @brief Pends (`send_to` the calling hart) or withdraws @p id on the calling hart. */
  [[nodiscard]] reloco::result<void> set_pending(std::uint32_t id, bool on) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (on)
      return send_to(Hart::current(), id);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    pending_[i].fetch_and(~irq::detail::bit_of(id), std::memory_order_acq_rel);
    return {};
  }
  [[nodiscard]] reloco::result<bool> pending(std::uint32_t id) const noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    return (pending_[i].load(std::memory_order_acquire) & irq::detail::bit_of(id)) != 0;
  }
  /** @brief IPIs are edges: a level request is `error::invalid_argument`. */
  [[nodiscard]] reloco::result<void> set_trigger(std::uint32_t id, hw::irq_config cfg) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    if (cfg.trigger == hw::irq_trigger::level)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }
  [[nodiscard]] reloco::result<void> claim(std::uint32_t id) noexcept { return checked(id); }
  /** @brief An IPI is taken by whichever hart it is sent to: this only records @p hart (one the device has). */
  [[nodiscard]] reloco::result<void> set_target(std::uint32_t id, std::uint32_t hart) noexcept {
    RELOCO_RETURN_IF_ERROR(checked(id));
    RELOCO_RETURN_IF_ERROR(index_of(hart));
    if (const reloco::optional<const hw::irq_source &> src = table_.get(id))
      src->set_target_cpu(hart);
    return {};
  }
  [[nodiscard]] reloco::result<void> route_to_current(std::uint32_t id) noexcept {
    return set_target(id, Hart::current());
  }

  // ------------------------------------------------------------------
  // Taking IPIs
  // ------------------------------------------------------------------

  /**
   * @brief From the calling hart's software interrupt (`mcause` 3 for the MSWI, `scause` 1 for the SSWI): clears
   * it, then calls the handler of each enabled pending identity, lowest first. Masked identities stay pending.
   */
  irq::dispatch_result dispatch() noexcept {
    irq::dispatch_result r;
    const auto i = current_index();
    if (!i)
      return r;
    (void)acknowledge(*i);
    std::uint32_t taken = pending_[*i].exchange(0, std::memory_order_acquire);
    const std::uint32_t enabled = enabled_.load(std::memory_order_acquire);
    if (const std::uint32_t held = taken & ~enabled; held != 0)
      keep_pending(*i, held);
    taken &= enabled;
    for (std::uint32_t id = 1; id <= cfg_.ipis; ++id) {
      if ((taken & irq::detail::bit_of(id)) == 0)
        continue;
      deferred_ = false;
      const bool handled = table_.dispatch(id);
      if (handled)
        ++r.handled;
      else
        ++r.unhandled;
      if (deferred_ || !handled)
        mask(id);
    }
    deferred_ = false;
    return r;
  }

  /** @brief From a handler `dispatch` called: keep the identity masked until its thread calls `complete_deferred`
   * (IPIs sent meanwhile stay pending). */
  void defer_to_thread() noexcept { deferred_ = true; }
  [[nodiscard]] reloco::result<void> complete_deferred(std::uint32_t id, bool unmask = true) noexcept {
    return set_enabled(id, unmask);
  }
  [[nodiscard]] reloco::result<void> mask_for_thread(std::uint32_t id) noexcept { return set_enabled(id, false); }

  // ------------------------------------------------------------------
  // Hart hotplug and suspend
  // ------------------------------------------------------------------

  [[nodiscard]] static constexpr std::size_t hart_context_words() noexcept { return 1; }
  /** @brief Saves whether the calling hart's software interrupt is raised. */
  [[nodiscard]] reloco::result<void> save_hart(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    irq::detail::context_cursor<std::uint32_t> out(words);
    RELOCO_ASSIGN_OR_RETURN(const bool raised, is_raised(i));
    return out.put(raised ? 1u : 0u);
  }
  /** @brief Clears the calling hart's software interrupt before it goes offline (its pending word is kept). */
  [[nodiscard]] reloco::result<void> try_disable_hart() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    return acknowledge(i);
  }
  /** @brief Raises the calling hart's software interrupt again if it was raised, or if IPIs are pending for it. */
  [[nodiscard]] reloco::result<void> restore_hart(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t i, current_index());
    irq::detail::context_cursor<const std::uint32_t> in(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t raised, in.get());
    if (raised != 0 || pending_[i].load(std::memory_order_acquire) != 0)
      return raise_index(i);
    return {};
  }

  [[nodiscard]] static constexpr std::size_t context_words() noexcept { return 1; }
  /** @brief Saves the identities' masks. */
  [[nodiscard]] reloco::result<void> save(reloco::span<std::uint32_t> words) const noexcept {
    irq::detail::context_cursor<std::uint32_t> out(words);
    return out.put(enabled_.load(std::memory_order_acquire));
  }
  [[nodiscard]] reloco::result<void> restore(reloco::span<const std::uint32_t> words) noexcept {
    irq::detail::context_cursor<const std::uint32_t> in(words);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t mask_bits, in.get());
    enabled_.store(mask_bits & valid_bits(), std::memory_order_release);
    return {};
  }

  // ------------------------------------------------------------------
  // irqc_ref
  // ------------------------------------------------------------------

  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t id) & noexcept {
    return table_.try_get(id);
  }
  reloco::result<std::reference_wrapper<const hw::irq_source>> source(std::uint32_t) && = delete;
  /** @brief A software interrupt has no MSI. */
  [[nodiscard]] reloco::result<std::reference_wrapper<const hw::irq_source>> msi_source(std::uint32_t) & noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  [[nodiscard]] hw::irqc_capabilities capabilities() const noexcept {
    hw::irqc_capabilities caps;
    caps.max_sources = table_.highest();
    caps.supports_gsi_mapping = true;
    caps.supports_ipi = true;
    caps.supports_percpu_sources = true;
    return caps;
  }

private:
  [[nodiscard]] reloco::result<void> checked(std::uint32_t id) const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_state);
    if (id == 0 || id > cfg_.ipis)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }
  [[nodiscard]] reloco::result<std::uint32_t> current_index() const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_state);
    return index_of(Hart::current());
  }
  [[nodiscard]] std::uint32_t valid_bits() const noexcept {
    return cfg_.ipis >= max_ipis ? ~std::uint32_t{1} : ((std::uint32_t{1} << (cfg_.ipis + 1)) - 2);
  }
  /** Orders the pending word's update before the device write that interrupts the hart. */
  [[nodiscard]] reloco::result<void> raise_index(std::uint32_t i) noexcept {
    Sync::before_ipi();
    return regs_.write(aclint_regs::swi_stride * i, 1);
  }
  [[nodiscard]] reloco::result<void> acknowledge(std::uint32_t i) noexcept {
    if constexpr (Level == irq::privilege::machine) {
      return regs_.write(aclint_regs::swi_stride * i, 0);
    } else {
      (void)i;
      csr_.clear_ssip();
      return {};
    }
  }
  [[nodiscard]] reloco::result<bool> is_raised(std::uint32_t i) const noexcept {
    if constexpr (Level == irq::privilege::machine) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.read(aclint_regs::swi_stride * i));
      return (v & 1u) != 0;
    } else {
      (void)i;
      return csr_.ssip_pending(); // setssip reads as zero.
    }
  }
  /** Puts masked identities back; if one was unmasked meanwhile, its `set_enabled` may have missed them. */
  void keep_pending(std::uint32_t i, std::uint32_t held) noexcept {
    pending_[i].fetch_or(held, std::memory_order_acq_rel);
    if ((enabled_.load(std::memory_order_acquire) & held) != 0)
      (void)raise_index(i);
  }
  void mask(std::uint32_t id) noexcept {
    enabled_.fetch_and(~irq::detail::bit_of(id), std::memory_order_acq_rel);
    if (const reloco::optional<const hw::irq_source &> src = table_.get(id); src && !deferred_)
      src->set_enabled(false);
  }

  irq::detail::regs32 regs_;
  Csr csr_;
  aclint_swi_config cfg_{};
  reloco::span<const std::uint32_t> harts_{};
  reloco::span<aclint_ipi_word> pending_{};
  std::atomic<std::uint32_t> enabled_{0};
  irq::detail::line_table table_;
  bool initialized_ = false;
  bool deferred_ = false;
};

/** @brief The MSWI device (machine software interrupts, `msip`), or a CLINT's. */
template <typename Sync = irq::native_sync, typename Hart = irq::single_hart>
using aclint_mswi = aclint_swi<irq::privilege::machine, Sync, Hart>;
/** @brief The SSWI device (supervisor software interrupts, `setssip`). */
template <typename Sync = irq::native_sync, typename Hart = irq::single_hart, typename Csr = aclint_sip_csr>
using aclint_sswi = aclint_swi<irq::privilege::supervisor, Sync, Hart, Csr>;

} // namespace structo::arch::riscv

template <typename Hart> struct structo::hw::timer_traits<structo::arch::riscv::aclint_mtimer<Hart>> {
  using timer = structo::arch::riscv::aclint_mtimer<Hart>;
  [[nodiscard]] static reloco::result<void> try_start(timer &t, timer_mode mode, reloco::duration period) noexcept {
    return t.try_start(mode, period);
  }
  [[nodiscard]] static reloco::result<void> cancel(timer &t) noexcept { return t.cancel(); }
  [[nodiscard]] static reloco::result<bool> is_active(timer &t) noexcept { return t.is_active(); }
  [[nodiscard]] static reloco::result<void> try_wait(timer &t) noexcept { return t.try_wait(); }
  [[nodiscard]] static reloco::result<reloco::duration> remaining(timer &t) noexcept { return t.remaining(); }
  [[nodiscard]] static reloco::result<timer_capabilities> capabilities(timer &t) noexcept { return t.capabilities(); }
  [[nodiscard]] static reloco::result<void>
  set_callback(timer &t, reloco::function_ref<void()> cb RELOCO_LIFETIME_CAPTURE_BY(t)) noexcept {
    return t.set_callback(cb);
  }
  [[nodiscard]] static reloco::result<void> clear_callback(timer &t) noexcept { return t.clear_callback(); }
};

template <typename Hart> struct structo::hw::time_source_traits<structo::arch::riscv::aclint_mtimer<Hart>> {
  [[nodiscard]] static reloco::result<cycles> try_now(structo::arch::riscv::aclint_mtimer<Hart> &t) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t v, t.now());
    return cycles{v};
  }
  [[nodiscard]] static time_source_capabilities capabilities(structo::arch::riscv::aclint_mtimer<Hart> &t) noexcept {
    time_source_capabilities caps;
    caps.clock_hz = t.frequency_hz();
    caps.max_value = cycles{~std::uint64_t{0}};
    caps.is_monotonic = true;
    caps.is_per_cpu = false; // One mtime for every hart the device serves.
    return caps;
  }
};

template <typename Hart> struct structo::hw::clock_traits<structo::arch::riscv::aclint_mtimer<Hart>> {
  [[nodiscard]] static reloco::result<std::uint64_t>
  read_counter(structo::arch::riscv::aclint_mtimer<Hart> &t) noexcept {
    return t.now();
  }
  [[nodiscard]] static std::uint64_t frequency_hz(structo::arch::riscv::aclint_mtimer<Hart> &t) noexcept {
    return t.frequency_hz();
  }
};

template <structo::arch::riscv::irq::privilege Level, typename Sync, typename Hart, typename Csr>
struct structo::hw::irqc_traits<structo::arch::riscv::aclint_swi<Level, Sync, Hart, Csr>>
    : structo::arch::riscv::irq::detail::irqc_glue<structo::arch::riscv::aclint_swi<Level, Sync, Hart, Csr>> {
  static reloco::result<void> send_ipi(structo::arch::riscv::aclint_swi<Level, Sync, Hart, Csr> &d,
                                       reloco::span<const std::uint64_t> targets,
                                       structo::hw::irq_security_domain domain, std::uint32_t ipi_id) noexcept {
    return d.send_ipi(ipi_id, targets, domain);
  }
};
