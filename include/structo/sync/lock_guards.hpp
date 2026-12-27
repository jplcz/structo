// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file lock_guards.hpp
 * @brief Uniform RAII guards, proof token and callback helper for the *raw* spin locks
 * (`kernel_spin_lock`, `ticket_spin_lock`, `queue_spin_lock`, `rw_spin_lock`, `queue_rw_spin_lock`),
 * completing the set every locker in `structo::sync` offers:
 *
 * | Facility                  | Raw spin locks (this header)          | `irq_spin_lock`/`irq_rw_spin_lock`/`guarded_*`
 * |
 * |---------------------------|---------------------------------------|-----------------------------------------------|
 * | RAII guard                | `scoped_lock()` / `scoped_read_lock()` / `scoped_write_lock()` | `lock()` /
 * `read_lock()` / `write_lock()` | | Proof token               | `guard.token()` -> `lock_held_token`  |
 * `guard.token()` -> the `IrqLocker`'s token    | | Call wrapper              | `with_lock(f)` / `with_read_lock(f)` /
 * `with_write_lock(f)` | same names                   |
 *
 * `lock_held_token` is a zero-sized proof that a spin lock is currently held, so the caller is in atomic
 * context (the `reloco-atomic-context` checker treats the guards as `RELOCO_ATOMIC_SCOPE`). Callees demand
 * it by value:
 * @code
 * void touch_run_queue(structo::sync::lock_held_token held);  // caller must hold a spin lock
 *
 * void f(structo::sync::kernel_spin_lock<Traits> &lock) {
 *   auto g = lock.scoped_lock();      // acquires; releases at scope exit
 *   touch_run_queue(g.token());       // proof the lock is held
 *   lock.with_lock([](lock_held_token held) { touch_run_queue(held); }); // callback form
 * }
 * @endcode
 *
 * Callbacks passed to `with_*` may take either `()` or `(token)` (and, for the guarded mutexes,
 * `(value, token)`).
 */

#include <reloco/atomic_context.hpp>
#include <reloco/lifetime.hpp>
#include <structo/sync/spin_lock_traits.hpp>

#include <type_traits>

namespace structo::sync {

namespace detail {
struct no_irq_locker;
} // namespace detail

/**
 * @brief Zero-sized proof token that a spin lock is currently held (hence atomic context).
 *
 * Minted only by the guards in this header and by `detail::no_irq_locker` (the default locker of the
 * guarded mutexes), so holding one is evidence of a live lock. Do not use it after the guard is released.
 */
class RELOCO_ATOMIC_TOKEN lock_held_token {
private:
  struct private_tag {};
  explicit constexpr lock_held_token(private_tag) noexcept {}

  template <typename Lock, template <typename> class Ops> friend class basic_spin_guard;
  friend struct detail::no_irq_locker;
};

namespace detail {

/** @brief Calls `f(token)` if invocable that way, else `f()`. */
template <typename Token, typename F> decltype(auto) invoke_with_token(F &&f, Token token) noexcept {
  if constexpr (std::is_invocable_v<F, Token>) {
    return f(token);
  } else {
    return f();
  }
}

/** @brief Calls `f(value, token)`, `f(value)` or `f()`, whichever `f` accepts (first match wins). */
template <typename T, typename Token, typename F>
decltype(auto) invoke_with_value(F &&f, T &value, Token token) noexcept {
  if constexpr (std::is_invocable_v<F, T &, Token>) {
    return f(value, token);
  } else if constexpr (std::is_invocable_v<F, T &>) {
    return f(value);
  } else {
    return f();
  }
}

/** @brief Holds the queue node reference for node-based locks; empty otherwise. */
template <typename Node, bool Used> struct guard_node_slot {};
template <typename Node> struct RELOCO_POINTER guard_node_slot<Node, true> {
  Node &node;
};

/** @brief Acquire/release policy for exclusive locks (`lock()`/`unlock()`, optionally with a node). */
template <typename L> struct exclusive_ops {
  static constexpr bool uses_node = spin_lock_uses_node_v<L>;
  static void acquire(const L &l) noexcept { l.lock(); }
  static void acquire(const L &l, spin_lock_node_t<L> &n) noexcept { l.lock(n); }
  static void release(const L &l) noexcept { l.unlock(); }
  static void release(const L &l, spin_lock_node_t<L> &n) noexcept { l.unlock(n); }
};

/** @brief Acquire/release policy for the shared (reader) side; readers never take a node. */
template <typename L> struct read_ops {
  static constexpr bool uses_node = false;
  static void acquire(const L &l) noexcept { l.read_lock(); }
  static void release(const L &l) noexcept { l.read_unlock(); }
};

/** @brief Acquire/release policy for the writer side of a reader/writer lock (node only if the lock has one). */
template <typename L> struct write_ops {
  static constexpr bool uses_node = spin_lock_uses_node_v<L>;
  static void acquire(const L &l) noexcept { l.write_lock(); }
  static void acquire(const L &l, spin_lock_node_t<L> &n) noexcept { l.write_lock(n); }
  static void release(const L &l) noexcept { l.write_unlock(); }
  static void release(const L &l, spin_lock_node_t<L> &n) noexcept { l.write_unlock(n); }
};

} // namespace detail

/**
 * @brief RAII guard over a raw spin lock: acquires on construction, releases on destruction.
 *
 * Not copyable or movable (obtain it from the lock's `scoped_*()` member, which relies on guaranteed
 * elision), so the proof from `token()` is valid exactly as long as the guard object lives. A guard of a
 * node-based lock (`queue_spin_lock`, the writer side of `queue_rw_spin_lock`) takes the caller's
 * `node` and holds it by reference; the node must outlive the guard.
 * @tparam Lock Raw spin lock type.
 * @tparam Ops  Acquire/release policy (`detail::exclusive_ops`, `read_ops` or `write_ops`).
 */
template <typename Lock, template <typename> class Ops>
class [[nodiscard]] RELOCO_POINTER RELOCO_ATOMIC_SCOPE basic_spin_guard {
  using ops = Ops<Lock>;
  using node = detail::spin_lock_node_t<Lock>;
  static constexpr bool uses_node = ops::uses_node;

public:
  using lock_type = Lock;

  /** @brief Acquires `lock` (lock types without a queue node). */
  template <bool B = uses_node, std::enable_if_t<!B, int> = 0>
  explicit basic_spin_guard(const Lock &lock RELOCO_LIFETIMEBOUND) noexcept : m_lock(lock) {
    ops::acquire(m_lock);
  }

  /** @brief Acquires `lock` enqueuing caller-owned node `n` (queue-based locks). */
  template <bool B = uses_node, std::enable_if_t<B, int> = 0>
  basic_spin_guard(const Lock &lock RELOCO_LIFETIMEBOUND, node &n RELOCO_LIFETIMEBOUND) noexcept
      : m_lock(lock), m_slot{n} {
    ops::acquire(m_lock, n);
  }

  ~basic_spin_guard() noexcept {
    if constexpr (uses_node) {
      ops::release(m_lock, m_slot.node);
    } else {
      ops::release(m_lock);
    }
  }

  basic_spin_guard(const basic_spin_guard &) = delete;
  basic_spin_guard &operator=(const basic_spin_guard &) = delete;
  basic_spin_guard(basic_spin_guard &&) = delete;
  basic_spin_guard &operator=(basic_spin_guard &&) = delete;

  /** @brief Zero-sized proof that the lock is held; valid while this guard lives. */
  [[nodiscard]] lock_held_token token() const noexcept { return lock_held_token{lock_held_token::private_tag{}}; }

private:
  const Lock &m_lock;
  detail::guard_node_slot<node, uses_node> m_slot;
};

/** @brief Guard for exclusive spin locks (`kernel_spin_lock`, `ticket_spin_lock`, `queue_spin_lock`). */
template <typename Lock> using spin_guard = basic_spin_guard<Lock, detail::exclusive_ops>;

/** @brief Shared-side guard for `rw_spin_lock`/`queue_rw_spin_lock`. */
template <typename Lock> using spin_read_guard = basic_spin_guard<Lock, detail::read_ops>;

/** @brief Writer-side guard for `rw_spin_lock`/`queue_rw_spin_lock`. */
template <typename Lock> using spin_write_guard = basic_spin_guard<Lock, detail::write_ops>;

} // namespace structo::sync
