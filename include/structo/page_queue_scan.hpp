// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file page_queue_scan.hpp
 * @brief Page-daemon scan over an intrusive page queue whose lock is dropped while each page is processed.
 *
 * A daemon that ages or reclaims pages cannot hold the queue lock for a whole pass: the body needs other locks
 * (cache/object lock), may sleep for I/O, and other CPUs keep adding, removing and re-queueing pages meanwhile.
 * A plain list iterator would then point at a page that has been freed or moved. `page_queue_scan` keeps its
 * position in a **marker**: a dummy descriptor that sits *in the queue* right after the page last returned.
 * Because the marker (not a page) is the cursor, any page can leave the queue while the lock is dropped and
 * the scan still knows where to continue.
 *
 * Each step (`next()`, or the loop head of a range-for) takes the queue lock itself, moves the marker past the
 * next real page, and releases the lock before returning that page's handle. The loop body therefore runs
 * *without* the queue lock, and the page it was given is only a hint: **take the lock again (`locked()`) and
 * check that the page is still on this queue before acting on it.** Destroying the scan (including `break`,
 * `return` or an exception out of the loop) removes the marker.
 *
 * The queue is accessed through `Ops`, which you implement over your own intrusive queue:
 *
 * @code
 * struct active_queue_ops {
 *   using handle_type = page_handle;                       // a pointer-like/compressed page handle (copyable)
 *   // First page of the queue, skipping markers (any scan's marker); nullopt when empty. Lock is held.
 *   reloco::optional<handle_type> first() noexcept;
 *   // Page after 'pos' in the queue, skipping markers; nullopt at the tail. 'pos' may be our marker. Lock held.
 *   reloco::optional<handle_type> next_after(handle_type pos) noexcept;
 *   // Link 'marker' right after 'pos' / unlink it. Lock held. The marker is a descriptor with queue links
 *   // that your own queue code recognises as "not a real page" (so other scans and reclaim skip it).
 *   void insert_after(handle_type pos, handle_type marker) noexcept;
 *   void remove(handle_type marker) noexcept;
 * };
 *
 * // Typical daemon pass: 'marker' is a per-daemon (or per-queue-and-daemon) descriptor allocated once.
 * structo::page_queue_scan scan(ops, queue_lock, marker, decay_scan_count(...));   // 4th arg: max_visits
 * while (const auto next = scan.next()) {                   // queue lock is NOT held in the body
 *   const auto page = *next;
 *   scan.locked([&] {                                       // re-take it to validate and to move the page
 *     if (!still_on_active_queue(page)) return;             // freed / moved / re-queued meanwhile: skip
 *     age_or_demote(page);                                  // e.g. page_decay<>::step + queue_move
 *   });
 * }
 * @endcode
 *
 * Integration:
 * - **Page decay:** pass `decay_scan_count()` as `max_visits` and run `page_decay::step()` in `locked()` (or
 *   under the cache lock first, then `locked()` for the queue move; keep the documented lock order).
 * - **Hotplug/offline:** pages being isolated are removed from the queue under the queue lock, which the scan
 *   tolerates by design; the marker descriptor must itself never live in an offlining segment (allocate it
 *   statically).
 * - **Several daemons / queues:** give each scan its own marker. `Ops::first/next_after` must skip every
 *   marker so scans never return each other's markers as pages.
 * - **Early skip (no lock drop):** pass a `skip` predicate as the 5th argument. It runs *with the queue lock held*
 *   on each candidate page, before the lock is released; pages it rejects (e.g. busy/wired/locked pages) are
 *   stepped over inside the same locked step and are never returned, so the body and its lock round-trip are
 *   avoided. Skipped pages do not count towards `max_visits`. The predicate must be cheap and non-blocking.
 * - **Chunked pass:** see `page_queue_chunked_scan` below (a separate, retained iterator).
 * - A page re-queued at the tail while being scanned can be returned again; use `max_visits` to bound a pass.
 */

#include <reloco/iterator.hpp>
#include <reloco/optional.hpp>

#include <cstddef>

namespace structo {

/** Default skip predicate: never skips. */
struct page_queue_no_skip {
  template <typename H> constexpr bool operator()(const H &) const noexcept { return false; }
};

template <typename Ops, typename Lockable, typename Skip = page_queue_no_skip>
class RELOCO_POINTER page_queue_scan
    : public reloco::iterator_adaptor<page_queue_scan<Ops, Lockable, Skip>, typename Ops::handle_type> {
public:
  using handle_type = typename Ops::handle_type;
  using item_type = handle_type;

  /**
   * @param ops        Queue accessors (see file comment); held by reference.
   * @param lock       BasicLockable guarding the queue (`lock()` / `unlock()`); held by reference.
   * @param marker     Descriptor used as the in-queue cursor; must not be in the queue at construction.
   * @param max_visits Stop after this many pages (0 = until the tail).
   * @param skip       `bool(handle_type)`, called with the queue lock held; true = step over the page.
   */
  page_queue_scan(Ops &ops RELOCO_LIFETIMEBOUND, Lockable &lock RELOCO_LIFETIMEBOUND, handle_type marker,
                  std::size_t max_visits = 0, Skip skip = Skip{}) noexcept
      : ops_(ops), lock_(lock), marker_(marker), max_visits_(max_visits), skip_(skip) {}

  page_queue_scan(const page_queue_scan &) = delete;
  page_queue_scan &operator=(const page_queue_scan &) = delete;

  ~page_queue_scan() { finish(); }

  /** Next page after the marker, or nullopt at the tail / after `max_visits` pages. Takes the lock itself. */
  [[nodiscard]] reloco::optional<handle_type> next_impl() noexcept {
    if (done_) {
      return reloco::nullopt;
    }
    if (max_visits_ != 0 && visited_ >= max_visits_) {
      finish();
      return reloco::nullopt;
    }
    lock_.lock();
    reloco::optional<handle_type> found = linked_ ? ops_.next_after(marker_) : ops_.first();
    while (found && skip_(*found)) {
      found = ops_.next_after(*found); // stepped over under the same lock hold
    }
    if (linked_) {
      ops_.remove(marker_);
      linked_ = false;
    }
    if (found) {
      ops_.insert_after(*found, marker_);
      linked_ = true;
    }
    lock_.unlock();
    if (!found) {
      done_ = true;
      return reloco::nullopt;
    }
    ++visited_;
    return found;
  }

  /** Runs `fn` with the queue lock held (the lock is not held in the loop body itself). */
  template <typename Fn> void locked(Fn &&fn) noexcept {
    lock_.lock();
    fn();
    lock_.unlock();
  }

  /** Ends the scan early and unlinks the marker (also done by the destructor). */
  void finish() noexcept {
    if (linked_) {
      lock_.lock();
      ops_.remove(marker_);
      lock_.unlock();
      linked_ = false;
    }
    done_ = true;
  }

  [[nodiscard]] std::size_t visited() const noexcept { return visited_; }
  [[nodiscard]] bool done() const noexcept { return done_; }

  /** Gives back one visit of the budget (the page just returned turned out not to count, e.g. it was requeued). */
  void uncount() noexcept {
    if (visited_ != 0) {
      --visited_;
    }
  }

  /** Unlinks the marker and rewinds so the next step starts from the head again. */
  void restart() noexcept {
    finish();
    done_ = false;
    visited_ = 0;
  }

private:
  Ops &ops_;
  Lockable &lock_;
  handle_type marker_;
  std::size_t max_visits_;
  Skip skip_;
  std::size_t visited_{0};
  bool linked_{false};
  bool done_{false};
};

/**
 * @brief Retained scan that walks the queue in `chunks` slices, each up to `ceil(size / chunks)` pages.
 *
 * Keep this object alive across runs: its in-queue marker is the cursor, so every `chunk(size)` continues where
 * the previous one stopped. Each chunk is an ordinary scan loop (lock not held in the body, optional skip
 * predicate run under the lock; skipped pages don't count towards the chunk). `size` is passed per run because
 * the queue length changes between runs; the chunk length is recomputed from it each time.
 *
 * @code
 * // 'marker': a per-daemon descriptor. 4: the whole queue is covered in about 4 runs.
 * structo::page_queue_chunked_scan scan(ops, queue_lock, marker, 4, [&](page_handle p) { return is_busy(p); });
 * // Called once per daemon wake-up (timer tick, memory-pressure event, ...):
 * for (auto page : scan.chunk(queue_len)) {      // queue_len: current page count of the queue
 *   process(page);                                // queue lock NOT held; use scan.locked() to validate/move
 * }
 * if (scan.done()) scan.restart();               // tail reached: begin a new pass on the next run
 * @endcode
 */
template <typename Ops, typename Lockable, typename Skip = page_queue_no_skip>
class RELOCO_POINTER page_queue_chunked_scan
    : public reloco::iterator_adaptor<page_queue_chunked_scan<Ops, Lockable, Skip>, typename Ops::handle_type> {
public:
  using handle_type = typename Ops::handle_type;
  using item_type = handle_type;

  /** @param chunks Number of slices the whole queue is split into (0 is treated as 1). Other args as `page_queue_scan`.
   */
  page_queue_chunked_scan(Ops &ops RELOCO_LIFETIMEBOUND, Lockable &lock RELOCO_LIFETIMEBOUND, handle_type marker,
                          std::size_t chunks, Skip skip = Skip{}) noexcept
      : chunks_(chunks == 0 ? 1 : chunks), scan_(ops, lock, marker, 0, skip) {}

  page_queue_chunked_scan(const page_queue_chunked_scan &) = delete;
  page_queue_chunked_scan &operator=(const page_queue_chunked_scan &) = delete;

  /** Starts a run of up to `ceil(size / chunks)` pages (at least 1) and returns the range to loop over. */
  page_queue_chunked_scan &chunk(std::size_t size) & noexcept RELOCO_LIFETIMEBOUND {
    limit_ = (size + chunks_ - 1) / chunks_;
    if (limit_ == 0) {
      limit_ = 1;
    }
    taken_ = 0;
    return *this;
  }

  [[nodiscard]] reloco::optional<handle_type> next_impl() noexcept {
    if (taken_ >= limit_) {
      return reloco::nullopt; // chunk boundary; marker stays linked
    }
    auto r = scan_.next_impl();
    if (r) {
      ++taken_;
    }
    return r;
  }

  template <typename Fn> void locked(Fn &&fn) noexcept { scan_.locked(static_cast<Fn &&>(fn)); }

  /** True once the tail was reached (the marker is already unlinked). */
  [[nodiscard]] bool done() const noexcept { return scan_.done(); }

  /** Drops the cursor (unlinking the marker) so the next `chunk()` starts again from the head. */
  void restart() noexcept { scan_.restart(); }

private:
  std::size_t chunks_;
  page_queue_scan<Ops, Lockable, Skip> scan_;
  std::size_t limit_{0};
  std::size_t taken_{0};
};

/**
 * @brief Scan whose body can requeue the page it was handed, without counting it against the budget.
 *
 * The usual pattern: the daemon locks the page's cache, re-checks that the page is in the state it expected and,
 * if it cannot be processed now (busy, wired, ...), moves it elsewhere in the queue. `requeue()` runs your
 * callback with the queue lock held and a reference to the queue, then returns the page's visit to the budget:
 * **requeued pages don't count towards `max_visits`** (neither do pages rejected by the skip predicate).
 *
 * Requeueing to the *back of the scanned queue* makes the scan see the page again at the tail, so a hard cap
 * `max_examined` (every page returned, requeued or not; 0 = unlimited) is available to bound the pass.
 *
 * @code
 * // 'queue': the page_queue being scanned; 'queue_lock': its lock; 'marker': per-daemon cursor descriptor;
 * // 32: process at most 32 pages that were NOT requeued; 256: never examine more than 256 pages in total.
 * structo::page_queue_requeue_scan scan(ops, queue, queue_lock, marker, 32, 256);
 * while (const auto next = scan.next()) {           // queue lock NOT held here
 *   const auto page = *next;
 *   lock_cache_of(page);                            // caller's own locks first (lock order: cache, then queue)
 *   if (!still_in_expected_state(page)) { unlock_cache_of(page); continue; }
 *   if (is_busy(page) || is_wired(page)) {
 *     // Runs under the queue lock; 'q' is the scanned queue. Move the page to the tail and don't charge the budget.
 *     scan.requeue([&](auto &q) { q.move_to_back(page); });
 *   } else {
 *     reclaim(page);                                // counts as a processed page
 *   }
 *   unlock_cache_of(page);
 * }
 * @endcode
 */
template <typename Ops, typename Lockable, typename Queue, typename Skip = page_queue_no_skip>
class RELOCO_POINTER page_queue_requeue_scan
    : public reloco::iterator_adaptor<page_queue_requeue_scan<Ops, Lockable, Queue, Skip>, typename Ops::handle_type> {
public:
  using handle_type = typename Ops::handle_type;
  using item_type = handle_type;

  /**
   * @param queue        The scanned queue, handed to `requeue()` callbacks.
   * @param max_visits   Stop after this many pages that were not requeued/skipped (0 = no limit).
   * @param max_examined Hard cap on pages returned including requeued ones (0 = no limit).
   */
  page_queue_requeue_scan(Ops &ops RELOCO_LIFETIMEBOUND, Queue &queue RELOCO_LIFETIMEBOUND,
                          Lockable &lock RELOCO_LIFETIMEBOUND, handle_type marker, std::size_t max_visits = 0,
                          std::size_t max_examined = 0, Skip skip = Skip{}) noexcept
      : queue_(queue), lock_(lock), max_examined_(max_examined), scan_(ops, lock, marker, max_visits, skip) {}

  page_queue_requeue_scan(const page_queue_requeue_scan &) = delete;
  page_queue_requeue_scan &operator=(const page_queue_requeue_scan &) = delete;

  [[nodiscard]] reloco::optional<handle_type> next_impl() noexcept {
    if (max_examined_ != 0 && examined_ >= max_examined_) {
      scan_.finish();
      return reloco::nullopt;
    }
    auto r = scan_.next_impl();
    if (r) {
      ++examined_;
    }
    return r;
  }

  /**
   * Runs `fn(queue)` with the queue lock held (use it to move/requeue the page just returned) and refunds that
   * page's visit. Call it at most once per returned page.
   */
  template <typename Fn> void requeue(Fn &&fn) noexcept {
    lock_.lock();
    fn(queue_);
    lock_.unlock();
    scan_.uncount();
  }

  /** Runs `fn(queue)` with the queue lock held; the visit is still charged. */
  template <typename Fn> void locked(Fn &&fn) noexcept {
    lock_.lock();
    fn(queue_);
    lock_.unlock();
  }

  [[nodiscard]] Queue &queue() & noexcept RELOCO_LIFETIMEBOUND { return queue_; }
  [[nodiscard]] Lockable &queue_lock() & noexcept RELOCO_LIFETIMEBOUND { return lock_; }
  void finish() noexcept { scan_.finish(); }
  [[nodiscard]] std::size_t visited() const noexcept { return scan_.visited(); }
  [[nodiscard]] std::size_t examined() const noexcept { return examined_; }

private:
  Queue &queue_;
  Lockable &lock_;
  std::size_t max_examined_;
  std::size_t examined_{0};
  page_queue_scan<Ops, Lockable, Skip> scan_;
};

} // namespace structo
