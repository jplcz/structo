// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file snapshot_domain.hpp
 * @brief `structo::snapshot_domain<T, Traits>`: lock-free reads of the current value of `T`, with updates that
 * return only when no reader can still observe the previous value (a grace period).
 *
 * ## Model
 *
 * The domain keeps two slots holding a `T` each; one is *current*. A reader pins the current slot for the
 * lifetime of a `read_guard` (an increment of a per-shard counter - no lock, no allocation; the guard may be
 * held across preemption or sleep) and gets a `const T &`. Anything reachable from that reference (for
 * example page descriptors found through a `memory_segment_map`) stays valid until the guard is destroyed.
 *
 * An update, serialized with other updates by `Traits::mutex_type`, builds the next value into the *other*
 * slot, publishes it with one atomic store, and then blocks until every reader that pinned the old slot has
 * left. When `update()` returns, the old value is unreachable by any thread and whatever it referred to can be
 * released. `update_async()` skips the wait; call `synchronize()` (or let the next update do it) before
 * releasing anything the old value pointed to.
 *
 * Readers must not call `update()`/`synchronize()` while holding a guard (the writer would wait for itself).
 *
 * ## Traits
 *
 * @code
 * struct my_traits {
 *   // Reader counter shards (power of two); spreads cache-line contention, any value works.
 *   static constexpr std::size_t shards = 8;
 *   // Which shard the calling thread uses, typically the current CPU id.
 *   static std::size_t current_shard() noexcept { return this_cpu_id(); }
 *   // Serializes writers; may sleep. Use structo::no_writer_lock if the caller already serializes them.
 *   using mutex_type = my_sleep_mutex; // lock() / unlock()
 *   // Futex-style blocking used only by the writer waiting for readers to drain: block while word == seen;
 *   // returning spuriously is fine because the domain re-checks.
 *   static void wait(std::atomic<std::uint32_t> &word, std::uint32_t seen) noexcept { park_on(word, seen); }
 *   static void wake_all(std::atomic<std::uint32_t> &word) noexcept { unpark_all(word); }
 * };
 *
 * structo::snapshot_domain<config, my_traits> cfg;     // T must be default constructible and movable
 * { auto g = cfg.read(); use(g->value); }              // reader: valid while 'g' lives
 * (void)cfg.update([](const config &cur) -> reloco::result<config> { config n = cur; n.value++; return n; });
 * @endcode
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/send_sync.hpp>
#include <reloco/unsafe_cell.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace structo {

/**
 * `Traits::mutex_type` for callers that already serialize every `update()` / `synchronize()` themselves
 * (e.g. the OS memory add/remove path always runs under one global hotplug lock). Readers never use it.
 * The caller's lock must also cover `update_async` callers; concurrent writers without one are a data race.
 */
struct no_writer_lock {
  void lock() noexcept {}
  void unlock() noexcept {}
};

/// Shared by readers and the writer alike (Rust's `&self` throughout): readers pin a slot with the atomic counters,
/// the writer rewrites only the slot no reader can pin, under its writer lock.
template <typename T, typename Traits> class snapshot_domain {
  static constexpr std::size_t shards = Traits::shards;
  static_assert(shards > 0 && (shards & (shards - 1)) == 0, "Traits::shards must be a power of two");

public:
  /** Pins the snapshot that was current at `read()`; releases it on destruction. */
  class [[nodiscard]] RELOCO_POINTER read_guard {
  public:
    read_guard(const read_guard &) = delete;
    read_guard &operator=(const read_guard &) = delete;
    read_guard &operator=(read_guard &&) = delete;
    read_guard(read_guard &&o) noexcept : dom_(o.dom_), slot_(o.slot_), shard_(o.shard_), live_(o.live_) {
      o.live_ = false;
    }
    ~read_guard() {
      if (live_) {
        dom_.leave(slot_, shard_);
      }
    }

    [[nodiscard]] const T &get() const & noexcept RELOCO_LIFETIMEBOUND {
      RELOCO_UNSAFE("the slot is pinned while this guard lives: the writer rewrites a slot only once its readers "
                    "drained, and readers only read") {
        return dom_.slots_[slot_].get();
      }
    }

    [[nodiscard]] const T &get() const && = delete;
    [[nodiscard]] const T &operator*() const & noexcept RELOCO_LIFETIMEBOUND { return get(); }
    [[nodiscard]] const T *operator->() const & noexcept RELOCO_LIFETIMEBOUND { return &get(); }

  private:
    friend class snapshot_domain;
    read_guard(const snapshot_domain &d RELOCO_LIFETIMEBOUND, std::size_t slot, std::size_t shard) noexcept
        : dom_(d), slot_(slot), shard_(shard) {}
    const snapshot_domain &dom_;
    std::size_t slot_;
    std::size_t shard_;
    bool live_{true};
  };

  snapshot_domain() = default;
  explicit snapshot_domain(T initial) noexcept(std::is_nothrow_move_assignable_v<T>) {
    slots_[0].get_mut() = std::move(initial);
  }
  snapshot_domain(const snapshot_domain &) = delete;
  snapshot_domain &operator=(const snapshot_domain &) = delete;

  /** Pins and returns the current value. Wait-free apart from the (rare) retry racing a publish. */
  [[nodiscard]] read_guard read() const noexcept RELOCO_LIFETIMEBOUND {
    const std::size_t shard = Traits::current_shard() & (shards - 1);
    for (;;) {
      const std::size_t s = active_.load(std::memory_order_acquire);
      counters_[s][shard].count.fetch_add(1, std::memory_order_seq_cst);
      if (active_.load(std::memory_order_seq_cst) == s) {
        return read_guard(*this, s, shard);
      }
      leave(s, shard); // a publish raced us; the slot we pinned may be rewritten, pin the new one
    }
  }

  /**
   * Builds the next value with `build(const T &current) -> reloco::result<T>`, publishes it, and waits until
   * no reader can see the previous one. On a build error nothing changes.
   */
  template <typename F> [[nodiscard]] reloco::result<void> update(F &&build) const noexcept {
    return do_update(std::forward<F>(build), true);
  }

  /**
   * Like `update`, but returns right after publishing. The previous value may still be read; call
   * `synchronize()` before releasing what it referenced. A following update waits first if needed.
   */
  template <typename F> [[nodiscard]] reloco::result<void> update_async(F &&build) const noexcept {
    return do_update(std::forward<F>(build), false);
  }

  /** Blocks until no reader holds a value older than the current one. */
  void synchronize() const noexcept {
    const writer_lock lock(*this);
    synchronize_locked(lock);
  }

  /** Writer-side view of the current value, unpinned: callers exclude updates while they use it. */
  [[nodiscard]] RELOCO_UNSAFE("callers exclude every update while they use the result, which no read guard pins")
      const T &current_for_writer() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("the caller excludes updates, so the active slot is not rewritten meanwhile") {
      return slots_[active_.load(std::memory_order_acquire)].get();
    }
  }

  [[nodiscard]] const T &current_for_writer() const && = delete;

private:
  struct alignas(64) shard_counter {
    mutable std::atomic<std::uint32_t> count{0};
  };

  // Writer-side state, guarded by the writer lock.
  struct writer_state {
    std::size_t drain_slot{0};
    bool drain_pending{false};
  };

  // The writer lock held: the writer state and the slot no reader pins are its holder's (Rust's `MutexGuard`).
  class RELOCO_POINTER writer_lock {
  public:
    explicit writer_lock(const snapshot_domain &d RELOCO_LIFETIMEBOUND) noexcept : d_(d) {
      RELOCO_UNSAFE("Traits::mutex_type is a lock (or, as no_writer_lock, the caller's own serialization of every "
                    "writer): its lock() and unlock() are made to be called by any writer") {
        d_.mutex_.get().lock();
      }
    }
    ~writer_lock() {
      RELOCO_UNSAFE("this guard locked it") { d_.mutex_.get().unlock(); }
    }
    writer_lock(const writer_lock &) = delete;
    writer_lock &operator=(const writer_lock &) = delete;

    [[nodiscard]] writer_state &state() const & noexcept RELOCO_LIFETIMEBOUND {
      RELOCO_UNSAFE("the writer lock is held: no other writer reaches the writer state, and readers never do") {
        return d_.writer_.get();
      }
    }
    [[nodiscard]] writer_state &state() const && = delete;

  private:
    const snapshot_domain &d_;
  };

  void leave(std::size_t slot, std::size_t shard) const noexcept {
    counters_[slot][shard].count.fetch_sub(1, std::memory_order_seq_cst);
    if (waiters_.load(std::memory_order_seq_cst) != 0) {
      drain_seq_.fetch_add(1, std::memory_order_seq_cst);
      Traits::wake_all(drain_seq_);
    }
  }

  [[nodiscard]] bool drained(std::size_t slot) const noexcept {
    for (std::size_t i = 0; i < shards; ++i) {
      if (counters_[slot][i].count.load(std::memory_order_seq_cst) != 0) {
        return false;
      }
    }
    return true;
  }

  template <typename F> reloco::result<void> do_update(F &&build, bool wait) const noexcept {
    const writer_lock lock(*this);
    synchronize_locked(lock); // the slot we are about to overwrite must have no readers
    const std::size_t cur = active_.load(std::memory_order_relaxed);
    const std::size_t next = cur ^ 1;
    auto built = [&] {
      RELOCO_UNSAFE("the active slot: readers share it, and only the writer, which holds the lock, rewrites slots") {
        return build(static_cast<const T &>(slots_[cur].get()));
      }
    }();
    if (!built) {
      return reloco::unexpected(built.error());
    }
    RELOCO_UNSAFE("the inactive slot under the writer lock: synchronize_locked drained its readers, and a reader "
                  "pins only the active slot (re-checked after pinning)") {
      slots_[next].get() = std::move(*built);
    }
    lock.state().drain_slot = cur;
    lock.state().drain_pending = true;
    active_.store(next, std::memory_order_seq_cst);
    if (wait) {
      synchronize_locked(lock);
    }
    return {};
  }

  void synchronize_locked(const writer_lock &lock) const noexcept {
    writer_state &w = lock.state();
    if (!w.drain_pending) {
      return;
    }
    waiters_.fetch_add(1, std::memory_order_seq_cst);
    for (;;) {
      const std::uint32_t seen = drain_seq_.load(std::memory_order_seq_cst);
      if (drained(w.drain_slot)) {
        break;
      }
      Traits::wait(drain_seq_, seen);
    }
    waiters_.fetch_sub(1, std::memory_order_seq_cst);
    w.drain_pending = false;
  }

  // Interior mutability (Rust's `UnsafeCell`): readers share the active slot, the writer rewrites the other.
  reloco::array<reloco::unsafe_cell<T>, 2> slots_{};
  // Atomics: shared mutation (Rust's `AtomicUsize` through `&self`).
  reloco::array<reloco::array<shard_counter, shards>, 2> counters_{};
  mutable std::atomic<std::size_t> active_{0};
  mutable std::atomic<std::uint32_t> waiters_{0};
  mutable std::atomic<std::uint32_t> drain_seq_{0};
  reloco::unsafe_cell<typename Traits::mutex_type> mutex_{};
  reloco::unsafe_cell<writer_state> writer_{};
};

} // namespace structo

namespace reloco {

// Rust's `unsafe impl<T: Send + Sync> Sync for SnapshotDomain<T>`: readers share a `&T` across threads, the writer
// moves a new T in from its own thread, and every other change is an atomic or under the writer lock.
template <typename T, typename Traits>
struct RELOCO_UNSAFE("readers only read a pinned slot, the writer rewrites only the slot no reader can pin, under "
                     "its writer lock; the counters are atomics") is_sync<structo::snapshot_domain<T, Traits>>
    : std::bool_constant<is_send_v<T> && is_sync_v<T> && is_sync_v<typename Traits::mutex_type>> {};

} // namespace reloco
