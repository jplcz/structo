// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file timer_queue.hpp
 * @brief `structo::sim::timer_queue<N>`: deterministic simulated time. Blocks schedule one-shot or periodic
 * callbacks at a tick delay; the host drives time with `advance()`, so delays, countdown timers, DMA completion and
 * watchdogs are reproducible and independent of wall-clock time.
 *
 * Tick duration is whatever the integrator decides (a CPU cycle, a microsecond, ...). Callbacks run in deadline
 * order (ties: scheduling order) with `now()` equal to their deadline, and may schedule or cancel timers: the queue
 * is shared (Rust `&self`), its slots are cells.
 *
 * @code
 * // The callback: called when the timer fires with the simulated time of the event.
 * int fired = 0;
 * auto done = [&fired](std::uint64_t) noexcept { ++fired; };
 *
 * structo::sim::timer_queue<8> timers;          // up to 8 pending timers
 * auto h = timers.try_schedule(100, done);       // one-shot, 100 ticks from now
 * auto p = timers.try_schedule(10, done, 10);    // first at +10, then every 10 ticks
 * timers.advance(25);                            // runs the periodic timer at 10 and 20: fired == 2
 * timers.cancel(*p);                             // stop the periodic timer
 * timers.advance(100);                           // the one-shot fires at 100: fired == 3
 * @endcode
 */

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Timer callback. @p now is the simulated time the timer fired at. */
using timer_fn = reloco::function_ref<void(std::uint64_t now)>;

/** @brief Identifies one scheduled timer; stale handles (already fired/cancelled) are rejected, never aliased. */
struct timer_handle {
  std::uint32_t index = 0;
  std::uint32_t generation = 0;
};

/** @brief Pending-timer queue with capacity @p N. Not internally synchronized. */
template <std::size_t N> class RELOCO_POINTER timer_queue {
  static_assert(N >= 1, "timer_queue needs at least one slot");

public:
  /** @brief Current simulated time in ticks. */
  [[nodiscard]] std::uint64_t now() const noexcept { return now_.get(); }

  /**
   * @brief Schedules @p fn at `now() + delay`; if @p period is non-zero it re-arms every @p period ticks.
   * Fails with `capacity_exceeded`.
   */
  [[nodiscard]] reloco::result<timer_handle> try_schedule(std::uint64_t delay,
                                                          timer_fn fn RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                                          std::uint64_t period = 0) const noexcept {
    for (std::size_t i = 0; i < N; ++i) {
      slot s = slots_[i].get();
      if (s.active)
        continue;
      s.active = true;
      s.deadline = now_.get() + delay;
      s.period = period;
      s.fn = fn;
      s.seq = next_seq_.replace(next_seq_.get() + 1);
      slots_[i].set(s);
      return timer_handle{static_cast<std::uint32_t>(i & 0xffff'ffffu), s.generation};
    }
    return reloco::unexpected(reloco::error::capacity_exceeded);
  }

  /** @brief Cancels a pending timer. `not_found` if it already fired (one-shot), was cancelled or is stale. */
  [[nodiscard]] reloco::result<void> cancel(timer_handle h) const noexcept {
    if (!pending(h))
      return reloco::unexpected(reloco::error::not_found);
    retire(slots_[h.index]);
    return {};
  }

  /** @brief Whether @p h is still pending. */
  [[nodiscard]] bool pending(timer_handle h) const noexcept {
    if (h.index >= N)
      return false;
    const slot s = slots_[h.index].get();
    return s.active && s.generation == h.generation;
  }

  /** @brief Number of pending timers. */
  [[nodiscard]] std::size_t pending_count() const noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < N; ++i)
      n += slots_[i].get().active ? 1 : 0;
    return n;
  }

  /** @brief Deadline of the earliest pending timer, or `not_found` if none. */
  [[nodiscard]] reloco::result<std::uint64_t> try_next_deadline() const noexcept {
    const auto best = earliest_index();
    if (!best)
      return reloco::unexpected(reloco::error::not_found);
    return slots_[*best].get().deadline;
  }

  /** @brief Advances time by @p ticks, firing every timer that becomes due. Returns the number fired. */
  std::size_t advance(std::uint64_t ticks) const noexcept {
    const std::uint64_t now = now_.get();
    const std::uint64_t target = ticks > UINT64_MAX - now ? UINT64_MAX : now + ticks;
    return run_until(target);
  }

  /** @brief Advances to the next pending deadline (if any) and fires what is due there. Returns the number fired. */
  std::size_t step() const noexcept {
    const auto best = earliest_index();
    if (!best)
      return 0;
    const std::uint64_t deadline = slots_[*best].get().deadline;
    const std::uint64_t now = now_.get();
    return run_until(deadline > now ? deadline : now);
  }

  /** @brief Drops every pending timer and rewinds time to 0. Outstanding handles become stale. */
  void reset() const noexcept {
    for (std::size_t i = 0; i < N; ++i)
      if (slots_[i].get().active)
        retire(slots_[i]);
    now_.set(0);
  }

private:
  struct RELOCO_POINTER slot {
    std::uint64_t deadline = 0;
    std::uint64_t period = 0;
    reloco::optional<timer_fn> fn{};
    std::uint64_t seq = 0;
    std::uint32_t generation = 0;
    bool active = false;
  };

  static void retire(const reloco::cell<slot> &c) noexcept {
    slot s = c.get();
    s.active = false;
    s.fn.reset();
    ++s.generation;
    c.set(s);
  }

  [[nodiscard]] reloco::result<std::size_t> earliest_index() const noexcept {
    std::size_t best = N;
    std::uint64_t best_deadline = 0;
    std::uint64_t best_seq = 0;
    for (std::size_t i = 0; i < N; ++i) {
      const slot s = slots_[i].get();
      if (!s.active)
        continue;
      if (best == N || s.deadline < best_deadline || (s.deadline == best_deadline && s.seq < best_seq)) {
        best = i;
        best_deadline = s.deadline;
        best_seq = s.seq;
      }
    }
    if (best == N)
      return reloco::unexpected(reloco::error::not_found);
    return best;
  }

  std::size_t run_until(std::uint64_t target) const noexcept {
    std::size_t fired = 0;
    for (;;) {
      const auto ei = earliest_index();
      if (!ei)
        break;
      const reloco::cell<slot> &c = slots_[*ei];
      slot s = c.get();
      if (s.deadline > target)
        break;
      now_.set(s.deadline);
      const timer_fn fn = *s.fn;
      if (s.period != 0) {
        s.deadline += s.period; // re-arm before the call so the callback may cancel itself
        s.seq = next_seq_.replace(next_seq_.get() + 1);
        c.set(s);
      } else {
        retire(c);
      }
      fn(now_.get());
      ++fired;
    }
    now_.set(target);
    return fired;
  }

  reloco::array<reloco::cell<slot>, N> slots_{};
  reloco::cell<std::uint64_t> now_{0};
  reloco::cell<std::uint64_t> next_seq_{0};
};

} // namespace structo::sim
