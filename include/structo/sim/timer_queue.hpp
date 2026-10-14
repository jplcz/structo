// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file timer_queue.hpp
 * @brief `structo::sim::timer_queue<N>`: deterministic simulated time. Blocks schedule one-shot or periodic
 * callbacks (raw function pointers) at a tick delay; the host drives time with `advance()`, so delays, countdown
 * timers, DMA completion and watchdogs are reproducible and independent of wall-clock time.
 *
 * Tick duration is whatever the integrator decides (a CPU cycle, a microsecond, ...). Callbacks run in deadline
 * order (ties: scheduling order) with `now()` equal to their deadline, and may schedule or cancel timers.
 *
 * @code
 * // cb: called when the timer fires; ctx: what was passed to try_schedule(); now: the simulated time of the event.
 * static void done(void *ctx, std::uint64_t now) noexcept { ++*static_cast<int *>(ctx); }
 *
 * structo::sim::timer_queue<8> timers;          // up to 8 pending timers
 * int fired = 0;
 * auto h = timers.try_schedule(100, &done, &fired);        // one-shot, 100 ticks from now
 * auto p = timers.try_schedule(10, &done, &fired, 10);     // first at +10, then every 10 ticks
 * timers.advance(25);                                      // runs the periodic timer at 10 and 20: fired == 2
 * timers.cancel(*p);                                       // stop the periodic timer
 * timers.advance(100);                                     // the one-shot fires at 100: fired == 3
 * @endcode
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Timer callback. @p now is the simulated time the timer fired at. */
using timer_fn = void (*)(void *ctx, std::uint64_t now) noexcept;

/** @brief Identifies one scheduled timer; stale handles (already fired/cancelled) are rejected, never aliased. */
struct RELOCO_COPYABLE timer_handle {
  std::uint32_t index = 0;
  std::uint32_t generation = 0;
};

/** @brief Pending-timer queue with capacity @p N. Not internally synchronized. */
template <std::size_t N> class RELOCO_POINTER timer_queue {
  static_assert(N >= 1, "timer_queue needs at least one slot");

public:
  /** @brief Current simulated time in ticks. */
  [[nodiscard]] std::uint64_t now() const noexcept { return now_; }

  /**
   * @brief Schedules @p fn at `now() + delay`; if @p period is non-zero it re-arms every @p period ticks.
   * Fails with `invalid_argument` (null callback) or `capacity_exceeded`.
   */
  [[nodiscard]] reloco::result<timer_handle> try_schedule(std::uint64_t delay, timer_fn fn, void *ctx,
                                                          std::uint64_t period = 0) noexcept {
    if (fn == nullptr)
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::size_t i = 0; i < N; ++i) {
      slot &s = slots_[i];
      if (s.active)
        continue;
      s.active = true;
      s.deadline = now_ + delay;
      s.period = period;
      s.fn = fn;
      s.ctx = ctx;
      s.seq = next_seq_++;
      return timer_handle{static_cast<std::uint32_t>(i & 0xffff'ffffu), s.generation};
    }
    return reloco::unexpected(reloco::error::capacity_exceeded);
  }

  /** @brief Cancels a pending timer. `not_found` if it already fired (one-shot), was cancelled or is stale. */
  [[nodiscard]] reloco::result<void> cancel(timer_handle h) noexcept {
    if (h.index >= N || !slots_[h.index].active || slots_[h.index].generation != h.generation)
      return reloco::unexpected(reloco::error::not_found);
    retire(slots_[h.index]);
    return {};
  }

  /** @brief Whether @p h is still pending. */
  [[nodiscard]] bool pending(timer_handle h) const noexcept {
    return h.index < N && slots_[h.index].active && slots_[h.index].generation == h.generation;
  }

  /** @brief Number of pending timers. */
  [[nodiscard]] std::size_t pending_count() const noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < N; ++i)
      n += slots_[i].active ? 1 : 0;
    return n;
  }

  /** @brief Deadline of the earliest pending timer, or `not_found` if none. */
  [[nodiscard]] reloco::result<std::uint64_t> try_next_deadline() const noexcept {
    const auto best = earliest_index();
    if (!best)
      return reloco::unexpected(reloco::error::not_found);
    return slots_[*best].deadline;
  }

  /** @brief Advances time by @p ticks, firing every timer that becomes due. Returns the number fired. */
  std::size_t advance(std::uint64_t ticks) noexcept {
    const std::uint64_t target = ticks > UINT64_MAX - now_ ? UINT64_MAX : now_ + ticks;
    return run_until(target);
  }

  /** @brief Advances to the next pending deadline (if any) and fires what is due there. Returns the number fired. */
  std::size_t step() noexcept {
    const auto best = earliest_index();
    if (!best)
      return 0;
    const std::uint64_t deadline = slots_[*best].deadline;
    return run_until(deadline > now_ ? deadline : now_);
  }

  /** @brief Drops every pending timer and rewinds time to 0. Outstanding handles become stale. */
  void reset() noexcept {
    for (std::size_t i = 0; i < N; ++i)
      if (slots_[i].active)
        retire(slots_[i]);
    now_ = 0;
  }

private:
  struct RELOCO_POINTER slot {
    std::uint64_t deadline = 0;
    std::uint64_t period = 0;
    timer_fn fn = nullptr;
    void *ctx = nullptr;
    std::uint64_t seq = 0;
    std::uint32_t generation = 0;
    bool active = false;
  };

  static void retire(slot &s) noexcept {
    s.active = false;
    s.fn = nullptr;
    s.ctx = nullptr;
    ++s.generation;
  }

  [[nodiscard]] reloco::result<std::size_t> earliest_index() const noexcept {
    std::size_t best = N;
    for (std::size_t i = 0; i < N; ++i) {
      const slot &s = slots_[i];
      if (!s.active)
        continue;
      if (best == N || s.deadline < slots_[best].deadline ||
          (s.deadline == slots_[best].deadline && s.seq < slots_[best].seq))
        best = i;
    }
    if (best == N)
      return reloco::unexpected(reloco::error::not_found);
    return best;
  }

  std::size_t run_until(std::uint64_t target) noexcept {
    std::size_t fired = 0;
    for (;;) {
      const auto ei = earliest_index();
      if (!ei || slots_[*ei].deadline > target)
        break;
      slot &s = slots_[*ei];
      now_ = s.deadline;
      const timer_fn fn = s.fn;
      void *const ctx = s.ctx;
      if (s.period != 0) {
        s.deadline += s.period; // re-arm before the call so the callback may cancel itself
        s.seq = next_seq_++;
      } else {
        retire(s);
      }
      fn(ctx, now_);
      ++fired;
    }
    now_ = target;
    return fired;
  }

  reloco::array<slot, N> slots_{};
  std::uint64_t now_ = 0;
  std::uint64_t next_seq_ = 0;
};

} // namespace structo::sim
