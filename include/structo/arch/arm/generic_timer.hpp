// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file generic_timer.hpp
 * @brief The ARM Generic Timer, for AArch64 and AArch32 alike: a CPU's timers (`generic_timer<Regs>`, a
 * `hw::timer_ref` backend), the system counter as a CPU sees it (`generic_counter<Regs>`, a `hw::time_source_ref`
 * and `hw::clock_ref` backend), and the controls each exception level has over the levels below it
 * (`generic_timer_control<Regs>`). The registers come from a policy: `arm64/generic_timer_regs.hpp` (system
 * registers) or `arm/generic_timer_regs.hpp` (CP15), one type per timer, or a test's fake.
 *
 * @code
 * namespace arm = structo::arch::arm;
 * namespace arm64 = structo::arch::arm64;
 * // Non-secure EL1, one per CPU (per-CPU storage):
 * static arm::generic_timer<arm64::el1_virtual_timer> vtimer;
 * (void)vtimer.try_init();                               // CNTFRQ; disabled, nothing pending
 * structo::hw::timer_ref timer(vtimer);
 * (void)timer.set_callback(tick);
 * (void)timer.start_periodic(reloco::duration::from_millis(1));
 *
 * structo::hw::irqc_ref pic(gic);                       // PPI 27, level-sensitive
 * auto ppi = pic.map_intr(structo::hw::irq_map_data::from_gsi(vtimer.interrupt()));
 * (void)pic.setup_intr(*ppi, vtimer.interrupt_config(), on_vtimer); // on_vtimer: vtimer.handle_interrupt()
 * @endcode
 *
 * ## The timers, and who can use them
 *
 * | Timer (`generic_timer_kind`) | Registers (AArch64 / AArch32) | Compares with | PPI | Used from |
 * |---|---|---|---|---|
 * | `el1_physical` | `CNTP_*_EL0` / `CNTP_*` | `CNTPCT` | 30 | EL1 (if EL2 allows: `CNTHCTL.EL1PCEN`), EL2, EL3 |
 * | `el1_virtual` | `CNTV_*_EL0` / `CNTV_*` | `CNTVCT` (`CNTPCT - CNTVOFF`) | 27 | EL1, EL2, EL3 |
 * | `el2_physical` | `CNTHP_*_EL2` / `CNTHP_*` | `CNTPCT` | 26 | EL2 (Hyp mode), EL3 |
 * | `el2_virtual` | `CNTHV_*_EL2` (FEAT_VHE) | `CNTPCT` (its virtual offset is zero) | 28 | EL2, EL3 |
 * | `secure_el1_physical` | `CNTPS_*_EL1` / `CNTP_*` in Secure state | `CNTPCT` | 29 | EL3; Secure EL1 if EL3 allows
 * (`SCR_EL3.ST`) | | `secure_el2_physical` | `CNTHPS_*_EL2` (FEAT_SEL2) | `CNTPCT` | 20 | Secure EL2, EL3 | |
 * `secure_el2_virtual` | `CNTHVS_*_EL2` (FEAT_SEL2) | `CNTPCT` (its virtual offset is zero) | 19 | Secure EL2, EL3 |
 *
 * The PPIs are the Server Base System Architecture's, which the devicetree's `arm,armv8-timer` node normally lists
 * (`generic_timer_config::ppi` overrides). Every timer's output is level-sensitive and stays asserted while the
 * timer is enabled, unmasked and due: `handle_interrupt` re-arms (periodic) or disables (one-shot) it, which
 * deasserts it, before the interrupt controller's end of interrupt.
 *
 * A timer the calling level cannot reach is `error::permission_denied` from `try_init`, as far as the policy can
 * tell: AArch64 policies know the exception level (`CurrentEL`) but not whether EL1 is Secure, or what EL2 and EL3
 * allow; AArch32 policies know Hyp and Monitor mode. Anything else traps, like the instruction would.
 *
 * ## What each level controls (`generic_timer_control`)
 *
 * - **EL3 (or the highest level):** `CNTFRQ`, the frequency software reads (`set_frequency`; the system counter's
 *   actual rate is the platform's), and on AArch64 whether Secure EL1 may use the Secure physical timer
 *   (`set_secure_el1_access`: `SCR_EL3.ST`).
 * - **EL2:** whether EL1 may read the physical counter and use the EL1 physical timer (`set_el1_access`:
 *   `CNTHCTL_EL2`, whose layout depends on `HCR_EL2.E2H`, which the policy reads), and the virtual offset
 *   (`set_virtual_offset`: `CNTVOFF_EL2`).
 * - **EL1 (or EL2 with E2H):** what EL0 may use (`set_el0_access`: `CNTKCTL_EL1`).
 *
 * ## Per CPU
 *
 * The timers are per CPU: keep one `generic_timer` per CPU (per-CPU storage) and bind a `timer_ref` to it on that
 * CPU (`timer_capabilities::is_per_cpu`). Each operation leaves the hardware consistent with the software state
 * before an interrupt can see it (the compare value is written before the timer is enabled; a timer is disabled
 * before its state changes).
 *
 * ## Suspend and CPU hotplug
 *
 * The timer state is the CPU's own: `save` (control and compare value, `context_words()` words), `try_disable`
 * before the CPU goes down, `restore` when it is back; a deadline that passed meanwhile fires at once. The system
 * counter keeps counting through CPU power-down; across a system suspend that stops it, restore `CNTVOFF`/the
 * platform's counter as the platform requires.
 */

#include "../../hw/clock_cycles.hpp"
#include "../../hw/clock_ref.hpp"
#include "../../hw/irqc_ref.hpp"
#include "../../hw/time_source_ref.hpp"
#include "../../hw/timer_ref.hpp"

#include <reloco/duration.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::arm {

/** @brief Which of a CPU's generic timers a register policy reaches. */
enum class generic_timer_kind : std::uint8_t {
  el1_physical,
  el1_virtual,
  el2_physical,
  el2_virtual,
  secure_el1_physical,
  secure_el2_physical,
  secure_el2_virtual,
};

/** @brief The timer's PPI as the Server Base System Architecture assigns it. */
[[nodiscard]] constexpr std::uint32_t default_ppi(generic_timer_kind kind) noexcept {
  switch (kind) {
  case generic_timer_kind::el1_physical:
    return 30;
  case generic_timer_kind::el1_virtual:
    return 27;
  case generic_timer_kind::el2_physical:
    return 26;
  case generic_timer_kind::el2_virtual:
    return 28;
  case generic_timer_kind::secure_el1_physical:
    return 29;
  case generic_timer_kind::secure_el2_physical:
    return 20;
  case generic_timer_kind::secure_el2_virtual:
    return 19;
  }
  return 0;
}

/** @brief `CNT*_CTL` bits. */
namespace generic_timer_ctl {
inline constexpr std::uint32_t enable = 1u << 0;
inline constexpr std::uint32_t imask = 1u << 1;
inline constexpr std::uint32_t istatus = 1u << 2;
} // namespace generic_timer_ctl

struct generic_timer_config {
  /** The counter's frequency; 0 reads `CNTFRQ` (which firmware must have set). */
  std::uint64_t frequency_hz = 0;
  /** The timer's interrupt; 0 is `default_ppi`. */
  std::uint32_t ppi = 0;
};

// ============================================================================
// A timer
// ============================================================================

/**
 * @brief One of a CPU's generic timers, through register policy @p Regs:
 *
 * @code
 * static constexpr generic_timer_kind kind;
 * bool accessible() const;                  // false if the calling level certainly cannot use the timer
 * std::uint64_t frequency() const;          // CNTFRQ
 * std::uint64_t count() const;              // the count the timer compares with, ordered after earlier code
 * std::uint32_t ctl() const;  void set_ctl(std::uint32_t);
 * std::uint64_t cval() const; void set_cval(std::uint64_t);
 * @endcode
 */
template <typename Regs> class RELOCO_POINTER generic_timer {
public:
  static constexpr generic_timer_kind kind = Regs::kind;

  explicit generic_timer(Regs regs = {}) noexcept : regs_(regs) {}
  generic_timer(const generic_timer &) = delete;
  generic_timer &operator=(const generic_timer &) = delete;

  /** @brief Disables the timer and reads the frequency; `error::permission_denied` if this level cannot use it,
   * `error::invalid_state` if the frequency is unknown (`CNTFRQ` reads 0 and none was given). */
  [[nodiscard]] reloco::result<void> try_init(const generic_timer_config &cfg = {}) noexcept {
    if (!regs_.accessible())
      return reloco::unexpected(reloco::error::permission_denied);
    const std::uint64_t hz = cfg.frequency_hz != 0 ? cfg.frequency_hz : regs_.frequency();
    if (hz == 0)
      return reloco::unexpected(reloco::error::invalid_state);
    regs_.set_ctl(0);
    hz_ = hz;
    ppi_ = cfg.ppi != 0 ? cfg.ppi : default_ppi(kind);
    active_ = false;
    expired_ = false;
    initialized_ = true;
    return {};
  }

  [[nodiscard]] std::uint64_t frequency_hz() const noexcept { return hz_; }
  /** @brief The count this timer compares with. */
  [[nodiscard]] std::uint64_t now() const noexcept { return regs_.count(); }
  /** @brief The timer's interrupt, and how to configure it at the interrupt controller. */
  [[nodiscard]] std::uint32_t interrupt() const noexcept { return ppi_ != 0 ? ppi_ : default_ppi(kind); }
  [[nodiscard]] static constexpr hw::irq_config interrupt_config() noexcept {
    return {hw::irq_trigger::level, hw::irq_polarity::active_high};
  }

  /** @brief Arms the timer for @p ticks of its counter (periodic: every @p ticks). */
  [[nodiscard]] reloco::result<void> start_ticks(hw::timer_mode mode, std::uint64_t ticks) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (ticks == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    regs_.set_ctl(0);
    return arm(mode, ticks, regs_.count() + ticks);
  }
  /** @brief Arms the timer once, for its counter reaching @p deadline. */
  [[nodiscard]] reloco::result<void> start_at(std::uint64_t deadline) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    regs_.set_ctl(0);
    return arm(hw::timer_mode::one_shot, 0, deadline);
  }
  [[nodiscard]] reloco::result<void> try_start(hw::timer_mode mode, reloco::duration period) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    RELOCO_ASSIGN_OR_RETURN(const hw::cycles ticks, hw::checked_duration_to_cycles(period, hz_));
    return start_ticks(mode, ticks.raw());
  }
  [[nodiscard]] reloco::result<void> cancel() noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    regs_.set_ctl(0);
    active_ = false;
    expired_ = false;
    return {};
  }
  [[nodiscard]] reloco::result<bool> is_active() const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    return active_;
  }

  /** @brief `error::try_again` until the timer has expired since the last call. Reads the timer's status itself,
   * so it works with the interrupt masked (`set_polled`) or not routed. */
  [[nodiscard]] reloco::result<void> try_wait() noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (!expired_ && active_ && (regs_.ctl() & generic_timer_ctl::istatus) != 0)
      expire();
    if (!expired_)
      return reloco::unexpected(reloco::error::try_again);
    expired_ = false;
    return {};
  }

  [[nodiscard]] reloco::result<std::uint64_t> remaining_ticks() const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (!active_)
      return reloco::unexpected(reloco::error::invalid_state);
    const std::uint64_t t = regs_.count();
    return t >= deadline_ ? 0 : deadline_ - t;
  }
  [[nodiscard]] reloco::result<reloco::duration> remaining() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t ticks, remaining_ticks());
    return hw::checked_cycles_to_duration(hw::cycles{ticks}, hz_);
  }

  /** @brief Masks the timer's interrupt output (`IMASK`), for polling with `try_wait`/`wait`. */
  [[nodiscard]] reloco::result<void> set_polled(bool polled) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    polled_ = polled;
    if (active_)
      regs_.set_ctl(control());
    return {};
  }

  [[nodiscard]] reloco::result<void>
  set_callback(reloco::function_ref<void()> cb RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    callback_ = cb;
    return {};
  }
  [[nodiscard]] reloco::result<void> clear_callback() noexcept {
    callback_.reset();
    return {};
  }

  /**
   * @brief From the timer's interrupt: if it is due, re-arms it a period after its last deadline (periodic; missed
   * periods are skipped) or disables it (one-shot), marks it expired and calls the callback. Either deasserts the
   * timer's output. False if the timer was not due; a timer enabled but not armed through this driver is disabled.
   */
  bool handle_interrupt() noexcept {
    if (!initialized_)
      return false;
    const std::uint32_t c = regs_.ctl();
    if ((c & generic_timer_ctl::enable) == 0 || (c & generic_timer_ctl::istatus) == 0)
      return false;
    if (!active_) {
      regs_.set_ctl(0);
      return false;
    }
    expire();
    return true;
  }

  [[nodiscard]] hw::timer_capabilities capabilities() const noexcept {
    hw::timer_capabilities caps;
    caps.supports_one_shot = true;
    caps.supports_periodic = true;
    caps.is_per_cpu = true;
    caps.supports_callback = true;
    caps.clock_hz = hz_;
    if (hz_ != 0) {
      const auto tick = hw::checked_cycles_to_duration(hw::cycles{1}, hz_);
      if (tick) {
        caps.min_period = *tick;
        caps.resolution = *tick;
      }
    }
    return caps;
  }

  // ------------------------------------------------------------------
  // Suspend and CPU hotplug
  // ------------------------------------------------------------------

  [[nodiscard]] static constexpr std::size_t context_words() noexcept { return 3; }
  /** @brief Saves the timer's control and compare value. */
  [[nodiscard]] reloco::result<void> save(reloco::span<std::uint32_t> words) const noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (words.size() < context_words())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    const std::uint64_t cv = regs_.cval();
    words[0] = regs_.ctl() & (generic_timer_ctl::enable | generic_timer_ctl::imask);
    words[1] = static_cast<std::uint32_t>(cv);
    words[2] = static_cast<std::uint32_t>(cv >> 32);
    return {};
  }
  /** @brief Disables the timer before the CPU goes down. */
  [[nodiscard]] reloco::result<void> try_disable() noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    regs_.set_ctl(0);
    return {};
  }
  /** @brief Restores what `save` saved: the compare value first, then the control. */
  [[nodiscard]] reloco::result<void> restore(reloco::span<const std::uint32_t> words) noexcept {
    RELOCO_RETURN_IF_ERROR(ready());
    if (words.size() < context_words())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    regs_.set_ctl(0);
    regs_.set_cval((std::uint64_t{words[2]} << 32) | words[1]);
    regs_.set_ctl(words[0] & (generic_timer_ctl::enable | generic_timer_ctl::imask));
    return {};
  }

private:
  [[nodiscard]] reloco::result<void> ready() const noexcept {
    if (!initialized_)
      return reloco::unexpected(reloco::error::invalid_state);
    return {};
  }
  [[nodiscard]] std::uint32_t control() const noexcept {
    return generic_timer_ctl::enable | (polled_ ? generic_timer_ctl::imask : 0u);
  }
  /** The timer is disabled; sets the compare value, then enables it. */
  [[nodiscard]] reloco::result<void> arm(hw::timer_mode mode, std::uint64_t period, std::uint64_t deadline) noexcept {
    mode_ = mode;
    period_ = period;
    deadline_ = deadline;
    expired_ = false;
    active_ = true;
    regs_.set_cval(deadline);
    regs_.set_ctl(control());
    return {};
  }
  void expire() noexcept {
    if (mode_ == hw::timer_mode::periodic) {
      deadline_ += period_;
      const std::uint64_t t = regs_.count();
      if (deadline_ <= t)
        deadline_ = t + period_; // Missed whole periods: skipped.
      regs_.set_cval(deadline_);
    } else {
      active_ = false;
      regs_.set_ctl(0);
    }
    expired_ = true;
    if (callback_)
      (*callback_)();
  }

  Regs regs_;
  std::uint64_t hz_ = 0;
  std::uint64_t period_ = 0;
  std::uint64_t deadline_ = 0;
  reloco::optional<reloco::function_ref<void()>> callback_{};
  std::uint32_t ppi_ = 0;
  hw::timer_mode mode_ = hw::timer_mode::one_shot;
  bool active_ = false;
  bool expired_ = false;
  bool polled_ = false;
  bool initialized_ = false;
};

// ============================================================================
// The counter
// ============================================================================

/**
 * @brief The system counter as a CPU reads it, through policy @p Regs (`physical_counter`: `CNTPCT`;
 * `virtual_counter`: `CNTVCT`):
 *
 * @code
 * bool accessible() const; std::uint64_t frequency() const; std::uint64_t count() const;
 * @endcode
 */
template <typename Regs> class generic_counter {
public:
  explicit generic_counter(Regs regs = {}) noexcept : regs_(regs) {}

  /** @brief `error::permission_denied` if this level cannot read the counter; `error::invalid_state` without a
   * frequency. */
  [[nodiscard]] reloco::result<void> try_init(std::uint64_t frequency_hz = 0) noexcept {
    if (!regs_.accessible())
      return reloco::unexpected(reloco::error::permission_denied);
    hz_ = frequency_hz != 0 ? frequency_hz : regs_.frequency();
    if (hz_ == 0)
      return reloco::unexpected(reloco::error::invalid_state);
    return {};
  }
  [[nodiscard]] std::uint64_t now() const noexcept { return regs_.count(); }
  [[nodiscard]] std::uint64_t frequency_hz() const noexcept { return hz_; }

private:
  Regs regs_;
  std::uint64_t hz_ = 0;
};

// ============================================================================
// What each level controls
// ============================================================================

/** @brief What EL0 may use (`CNTKCTL`). */
struct generic_timer_el0_access {
  bool physical_counter = false;
  bool virtual_counter = false;
  bool physical_timer = false;
  bool virtual_timer = false;
};
/** @brief What EL1 may use of the physical counter and timer (`CNTHCTL`). */
struct generic_timer_el1_access {
  bool physical_counter = true;
  bool physical_timer = true;
};

/**
 * @brief The controls of the generic timer at the calling exception level, through policy @p Regs:
 *
 * @code
 * unsigned level() const;                                // 1..3, 0 if unknown
 * static constexpr bool has_secure_el1_control;          // SCR_EL3.ST exists (AArch64 EL3)
 * std::uint64_t cntfrq() const;  void set_cntfrq(std::uint64_t);
 * std::uint64_t scr() const;     void set_scr(std::uint64_t);
 * std::uint64_t cnthctl() const; void set_cnthctl(std::uint64_t);   bool e2h() const;
 * std::uint64_t cntvoff() const; void set_cntvoff(std::uint64_t);
 * std::uint64_t cntkctl() const; void set_cntkctl(std::uint64_t);
 * @endcode
 *
 * A control of a higher level than the caller's (when the policy knows the level) is `error::permission_denied`.
 */
template <typename Regs> class generic_timer_control {
public:
  explicit generic_timer_control(Regs regs = {}) noexcept : regs_(regs) {}

  /** @brief The frequency software reads from `CNTFRQ` (the highest exception level only). */
  [[nodiscard]] reloco::result<void> set_frequency(std::uint32_t hz) noexcept {
    if (hz == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    regs_.set_cntfrq(hz);
    return {};
  }
  [[nodiscard]] std::uint64_t frequency() const noexcept { return regs_.cntfrq(); }

  /** @brief EL3: whether Secure EL1 may use the Secure physical timer (`SCR_EL3.ST`). */
  [[nodiscard]] reloco::result<void> set_secure_el1_access(bool allowed) noexcept {
    RELOCO_RETURN_IF_ERROR(secure_control());
    const std::uint64_t scr = regs_.scr();
    regs_.set_scr(allowed ? scr | scr_st : scr & ~scr_st);
    return {};
  }
  [[nodiscard]] reloco::result<bool> secure_el1_access() const noexcept {
    RELOCO_RETURN_IF_ERROR(secure_control());
    return (regs_.scr() & scr_st) != 0;
  }

  /** @brief EL2: what EL1 may use of the physical counter and timer (`CNTHCTL`, either `HCR_EL2.E2H` layout). */
  [[nodiscard]] reloco::result<void> set_el1_access(generic_timer_el1_access access) noexcept {
    RELOCO_RETURN_IF_ERROR(at_least(2));
    const bool vhe = regs_.e2h();
    const std::uint64_t counter = vhe ? cnthctl_e2h_el1pcten : cnthctl_el1pcten;
    const std::uint64_t timer = vhe ? cnthctl_e2h_el1pten : cnthctl_el1pcen;
    std::uint64_t v = regs_.cnthctl() & ~(counter | timer);
    if (access.physical_counter)
      v |= counter;
    if (access.physical_timer)
      v |= timer;
    regs_.set_cnthctl(v);
    return {};
  }
  [[nodiscard]] reloco::result<generic_timer_el1_access> el1_access() const noexcept {
    RELOCO_RETURN_IF_ERROR(at_least(2));
    const bool vhe = regs_.e2h();
    const std::uint64_t v = regs_.cnthctl();
    generic_timer_el1_access a;
    a.physical_counter = (v & (vhe ? cnthctl_e2h_el1pcten : cnthctl_el1pcten)) != 0;
    a.physical_timer = (v & (vhe ? cnthctl_e2h_el1pten : cnthctl_el1pcen)) != 0;
    return a;
  }

  /** @brief EL2: `CNTVOFF`, the offset of the virtual count from the physical one. */
  [[nodiscard]] reloco::result<void> set_virtual_offset(std::uint64_t offset) noexcept {
    RELOCO_RETURN_IF_ERROR(at_least(2));
    regs_.set_cntvoff(offset);
    return {};
  }
  [[nodiscard]] reloco::result<std::uint64_t> virtual_offset() const noexcept {
    RELOCO_RETURN_IF_ERROR(at_least(2));
    return regs_.cntvoff();
  }

  /** @brief EL1 (or EL2 with E2H): what EL0 may use (`CNTKCTL`). */
  [[nodiscard]] reloco::result<void> set_el0_access(generic_timer_el0_access access) noexcept {
    RELOCO_RETURN_IF_ERROR(at_least(1));
    std::uint64_t v = regs_.cntkctl() & ~(kctl_pcten | kctl_vcten | kctl_vten | kctl_pten);
    v |= (access.physical_counter ? kctl_pcten : 0) | (access.virtual_counter ? kctl_vcten : 0) |
         (access.virtual_timer ? kctl_vten : 0) | (access.physical_timer ? kctl_pten : 0);
    regs_.set_cntkctl(v);
    return {};
  }
  [[nodiscard]] reloco::result<generic_timer_el0_access> el0_access() const noexcept {
    RELOCO_RETURN_IF_ERROR(at_least(1));
    const std::uint64_t v = regs_.cntkctl();
    generic_timer_el0_access a;
    a.physical_counter = (v & kctl_pcten) != 0;
    a.virtual_counter = (v & kctl_vcten) != 0;
    a.virtual_timer = (v & kctl_vten) != 0;
    a.physical_timer = (v & kctl_pten) != 0;
    return a;
  }

private:
  static constexpr std::uint64_t scr_st = std::uint64_t{1} << 11;
  static constexpr std::uint64_t cnthctl_el1pcten = 1u << 0; // E2H 0
  static constexpr std::uint64_t cnthctl_el1pcen = 1u << 1;
  static constexpr std::uint64_t cnthctl_e2h_el1pcten = 1u << 10; // E2H 1
  static constexpr std::uint64_t cnthctl_e2h_el1pten = 1u << 11;
  static constexpr std::uint64_t kctl_pcten = 1u << 0;
  static constexpr std::uint64_t kctl_vcten = 1u << 1;
  static constexpr std::uint64_t kctl_vten = 1u << 8;
  static constexpr std::uint64_t kctl_pten = 1u << 9;

  [[nodiscard]] reloco::result<void> at_least(unsigned el) const noexcept {
    const unsigned at = regs_.level();
    if (at != 0 && at < el)
      return reloco::unexpected(reloco::error::permission_denied);
    return {};
  }
  [[nodiscard]] reloco::result<void> secure_control() const noexcept {
    if constexpr (!Regs::has_secure_el1_control)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return at_least(3);
  }

  Regs regs_;
};

} // namespace structo::arch::arm

template <typename Regs> struct structo::hw::timer_traits<structo::arch::arm::generic_timer<Regs>> {
  using timer = structo::arch::arm::generic_timer<Regs>;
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

template <typename Regs> struct structo::hw::time_source_traits<structo::arch::arm::generic_counter<Regs>> {
  [[nodiscard]] static reloco::result<cycles> try_now(structo::arch::arm::generic_counter<Regs> &c) noexcept {
    return cycles{c.now()};
  }
  [[nodiscard]] static time_source_capabilities capabilities(structo::arch::arm::generic_counter<Regs> &c) noexcept {
    time_source_capabilities caps;
    caps.clock_hz = c.frequency_hz();
    caps.max_value = cycles{~std::uint64_t{0}};
    caps.is_monotonic = true;
    caps.is_per_cpu = false; // One system counter for every CPU.
    return caps;
  }
};

template <typename Regs> struct structo::hw::clock_traits<structo::arch::arm::generic_counter<Regs>> {
  [[nodiscard]] static reloco::result<std::uint64_t>
  read_counter(structo::arch::arm::generic_counter<Regs> &c) noexcept {
    return c.now();
  }
  [[nodiscard]] static std::uint64_t frequency_hz(structo::arch::arm::generic_counter<Regs> &c) noexcept {
    return c.frequency_hz();
  }
};
