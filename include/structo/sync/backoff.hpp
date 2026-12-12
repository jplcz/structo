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

namespace structo::sync {

/** @brief `reloco::backoff` under its structo name: see the file comment. */
class backoff : public reloco::backoff {
public:
  using reloco::backoff::backoff;
};

} // namespace structo::sync
