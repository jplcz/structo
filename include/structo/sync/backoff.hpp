// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file backoff.hpp
 * @brief `structo::sync::backoff`: a tiny, stack-only exponential-backoff
 * state machine for spin-wait loops polling some externally-owned state
 * (an atomic flag, a generation counter, a ring-buffer slot, ...) --
 * pulling out, as a reusable primitive, the same "capped, doubling burst
 * of `reloco::hint::spin_loop()` between each poll" pattern
 * `arch/ipi_dispatcher.hpp`'s `ipi_message::wait()` uses, so every other
 * spin-wait loop in a kernel port doesn't need to hand-roll it again.
 *
 * ## Why back off at all
 *
 * A tight spin loop that re-polls the same atomic every single iteration
 * (`while (!flag.load()) {}`) keeps re-issuing loads against the one
 * cache line another core needs *exclusive* ownership of to write its
 * own update -- the spinning core's own read traffic can measurably slow
 * down the very write it is waiting for, especially on many-core/SMT
 * hardware. Backing off -- waiting progressively longer between polls,
 * via a growing burst of `reloco::hint::spin_loop()` calls rather than a
 * fixed sleep -- cuts that read traffic down once it becomes clear the
 * wait isn't going to resolve in the first instant, while still reacting
 * quickly (one spin-wait hint, no delay at all) in the overwhelmingly
 * common case where the wait resolves almost immediately.
 *
 * ## Sensible defaults, no configuration required
 *
 * `backoff{}` doubles its spin-wait burst from 1 up to a cap of 1024
 * `reloco::hint::spin_loop()` calls per `spin()` -- the same constants
 * `ipi_message::wait()` used before this was extracted, chosen simply as
 * "enough doublings (eleven) to meaningfully space out a long wait
 * without ever leaving a single `spin()` call so long it noticeably
 * delays reacting to the state finally changing". Pass different
 * bounds to the constructor only if a specific call site has measured a
 * reason to.
 *
 * ## The locks of this folder
 *
 * A lock whose `Traits` have a `static constexpr std::uint32_t backoff_limit` uses that as its cap instead of 1024. A
 * waiting core may notice only after a whole burst that the lock is free, so small cores with short critical sections
 * are better off with 8 or 16:
 *
 * @code
 * struct kernel_lock_traits {
 *   // ... owner_type, current_owner()
 *   static constexpr std::uint32_t backoff_limit = 8;
 * };
 * @endcode
 *
 * With a lower cap a waiting core looks more often, and the locks' `softlock_detector` counts looks: it then traps
 * after less time. Raise its limit if that is too early.
 *
 * ## Usage
 *
 * @code
 * structo::sync::backoff bo;
 * while (!condition_met()) {
 *   bo.spin();
 * }
 *
 * // Or, equivalently, the single-predicate convenience form:
 * structo::sync::backoff::spin_until([] { return condition_met(); });
 * @endcode
 *
 * Construct one `backoff` per spin-wait loop (it is non-atomic,
 * non-shared, exactly one spinning thread/core ever touches one
 * instance) and call `reset()` only if the very same instance is reused
 * across multiple, logically separate waits.
 *
 * The implementation is `reloco::backoff` (`reloco/backoff.hpp`), which
 * also offers `is_saturated()`; this class only keeps the structo name
 * (and with it the GDB pretty printer, which matches on it).
 */

#include <reloco/backoff.hpp>

#include <cstdint>
#include <type_traits>

namespace structo::sync {

/** @brief `reloco::backoff` under its structo name: see the file comment. */
class backoff : public reloco::backoff {
public:
  using reloco::backoff::backoff;
};

namespace detail {

/** @brief The back-off of a lock with @p Traits: up to `Traits::backoff_limit` if there is one, else as usual. */
template <typename Traits, typename = void> struct backoff_for {
  [[nodiscard]] static constexpr backoff make() noexcept { return backoff(); }
};

template <typename Traits> struct backoff_for<Traits, std::void_t<decltype(Traits::backoff_limit)>> {
  [[nodiscard]] static constexpr backoff make() noexcept {
    return backoff(1, static_cast<std::uint32_t>(Traits::backoff_limit));
  }
};

} // namespace detail

} // namespace structo::sync
