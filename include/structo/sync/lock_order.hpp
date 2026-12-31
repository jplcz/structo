// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file lock_order.hpp
 * @brief `structo::sync::lock_order<Env>`: finds deadlocks before they happen, as Linux's lockdep and FreeBSD's
 * WITNESS do. For debug builds of kernels and firmware.
 *
 * It notes which locks are held when another one is acquired. If some code takes A and then B, and other code B and
 * then A, that is reported when both have run once, on whichever CPU, at any time: they need not meet. So is a lock
 * that an interrupt handler takes, if somebody holds it with interrupts enabled, directly or through others.
 *
 * What is ordered are not single locks but their classes (`lock_class`): "the lock of a run queue", say.
 *
 * @code
 * struct kernel_env {
 *   using flags_type = std::uint32_t;                                // as for irq_guard
 *   static flags_type hw_save_irqs() noexcept;
 *   static void hw_restore_irqs(flags_type) noexcept;
 *   static bool irqs_enabled() noexcept;
 *   static bool in_interrupt() noexcept;                             // in a handler of an interrupt
 *   static const structo::sync::held_locks<> &held() noexcept { return this_cpu().held; }
 *   static void report(const structo::sync::lock_order_report &r) noexcept { log("{}\n", r); backtrace(); }
 * };
 * inline const structo::sync::lock_order<kernel_env> order;
 *
 * inline const structo::sync::lock_class run_queue_class{"run queue", structo::sync::same_class::by_address};
 * using run_queue_lock = structo::sync::ticket_spin_lock<
 *     structo::sync::ordered_traits<kernel_lock_traits, order, run_queue_class>>;
 * @endcode
 *
 * All locks of the family of `kernel_spin_lock` can be followed that way; for others, call `acquiring`, `acquired` and
 * `releasing`. `held()` is that of the CPU for locks that cannot be preempted, and that of the thread for those that
 * sleep. A kernel with both needs a `lock_order` for each.
 *
 * - It costs some loads for each lock that is held. Only what was never seen before takes the checker's own lock.
 * - Its objects are constant-initialized, and work before constructors run.
 * - Everything is reported once. `report` runs with interrupts disabled and must not sleep. What it locks is not
 * followed.
 * - It sees only what runs. It knows nothing about interrupts that are enabled while a lock is held that was taken with
 *   them disabled.
 */

#include <structo/sync/irq_guard.hpp>
#include <structo/sync/lock_diagnostics.hpp>

#include <microfmt/microfmt.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/guarded_mutex.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/spin_lock.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace structo::sync {

/** @brief What holds for two locks of one class. */
enum class same_class : std::uint8_t {
  never,      ///< They are never held together.
  by_address, ///< They are, and the one with the lower address is taken first.
  any_order,  ///< They are, and something else keeps their order, which is not checked.
};

/** @brief Locks that have the same place in the order: usually all that one member or variable is. It stays for as long
 * as the program runs, and belongs to one `lock_order`. */
class lock_class {
public:
  explicit constexpr lock_class(const char *RELOCO_STATIC_STR name, same_class together = same_class::never) noexcept
      : name_(name), together_(together) {}
  lock_class(const lock_class &) = delete;
  lock_class &operator=(const lock_class &) = delete;

  [[nodiscard]] const char *RELOCO_STATIC_STR name() const noexcept { return name_; }
  [[nodiscard]] same_class together() const noexcept { return together_; }

private:
  template <typename, std::size_t> friend class lock_order;

  const char *RELOCO_STATIC_STR name_;
  same_class together_;
  mutable std::atomic<bool> reported_{false};    ///< For two locks of this class.
  mutable std::atomic<std::uint16_t> number_{0}; ///< From 1 on; 0: not known yet.
};

/** @brief The locks that a CPU, or thread, holds or waits for. */
template <std::size_t Depth = 24> class held_locks {
public:
  constexpr held_locks() noexcept = default;
  held_locks(const held_locks &) = delete;
  held_locks &operator=(const held_locks &) = delete;

  /** @brief How many there are. */
  [[nodiscard]] std::size_t size() const noexcept { return count_.get(); }

private:
  template <typename, std::size_t> friend class lock_order;

  struct entry {
    std::uintptr_t address = 0;
    std::uint16_t number = 0;
  };
  reloco::array<reloco::cell<entry>, Depth> entries_{};
  reloco::cell<std::size_t> count_{0};
  reloco::cell<bool> busy_{false}; ///< The checker is at work here: what it calls is not followed.
};

/** @brief What `Env::report` gets. */
class RELOCO_POINTER lock_order_report {
public:
  enum class kind : std::uint8_t {
    /// `lock()` was acquired with `held()` held. Elsewhere it was the other way round: `chain()` leads from `lock()` to
    /// `held()`, and each was held when the next was acquired.
    inversion,
    /// An interrupt handler takes the first of `chain()`; the last one, `lock()`, is held with interrupts enabled. An
    /// interrupt of who holds that waits for ever, if another CPU has the first and waits along the chain.
    interrupt,
    same_lock,        ///< `lock()` is acquired by who holds it.
    same_class_twice, ///< A second lock of a class, against its `same_class`.
    still_held,       ///< `lock()` is held where no lock may be (`expect_none_held`).
    too_many_held,    ///< More than `held_locks` has room for: some orders are missed.
    too_many_classes, ///< More than `lock_order` has room for: `lock()` is not followed.
  };

  [[nodiscard]] kind what() const noexcept { return kind_; }
  [[nodiscard]] const lock_class &lock() const noexcept RELOCO_LIFETIMEBOUND { return lock_; }
  [[nodiscard]] const lock_class &held() const noexcept RELOCO_LIFETIMEBOUND { return held_; }
  /** @brief The names of the classes, one after the other. */
  [[nodiscard]] reloco::span<const char *RELOCO_STATIC_STR const> chain() const noexcept { return chain_; }

private:
  template <typename, std::size_t> friend class lock_order;

  lock_order_report(kind k, const lock_class &lock RELOCO_LIFETIMEBOUND, const lock_class &held RELOCO_LIFETIMEBOUND,
                    reloco::span<const char *RELOCO_STATIC_STR const> chain RELOCO_LIFETIMEBOUND = {}) noexcept
      : lock_(lock), held_(held), chain_(chain), kind_(k) {}

  const lock_class &lock_;
  const lock_class &held_;
  reloco::span<const char *RELOCO_STATIC_STR const> chain_;
  kind kind_;
};

/** @brief See the file comment. `Classes`, a multiple of 32, is how many it can tell apart: it needs a quarter of
 * their square in bytes, and some more for each. */
template <typename Env, std::size_t Classes = 128> class lock_order {
  static_assert(Classes % 32 == 0 && Classes > 0 && Classes < 0xFFFF);
  static constexpr std::size_t words = Classes / 32;
  static constexpr std::uint8_t in_interrupt = 1;    // taken by a handler
  static constexpr std::uint8_t with_interrupts = 2; // held with interrupts enabled
  using kind = lock_order_report::kind;

public:
  constexpr lock_order() noexcept = default;
  lock_order(const lock_order &) = delete;
  lock_order &operator=(const lock_order &) = delete;

  /** @brief Before waiting for the lock of class `c` at `address`. */
  void acquiring(const lock_class &c RELOCO_REQUIRE_STATIC, std::uintptr_t address) const noexcept {
    enter(c, address, false);
  }
  /** @brief After getting it without having waited: that cannot deadlock, but what comes next can. */
  void acquired(const lock_class &c RELOCO_REQUIRE_STATIC, std::uintptr_t address) const noexcept {
    enter(c, address, true);
  }
  /** @brief Before letting go of it. Locks may be released in any order. */
  void releasing(std::uintptr_t address) const noexcept {
    const irq_guard<Env> quiet;
    const auto &held = Env::held();
    const std::size_t n = held.count_.get();
    for (std::size_t i = n; i-- > 0;)
      if (held.entries_[i].get().address == address) {
        for (std::size_t k = i + 1; k < n; ++k)
          held.entries_[k - 1].set(held.entries_[k].get());
        held.count_.set(n - 1);
        return;
      }
  }
  /** @brief `ordered_traits` calls this. */
  void note(lock_event event, const lock_class &c RELOCO_REQUIRE_STATIC, std::uintptr_t address) const noexcept {
    if (event == lock_event::releasing)
      releasing(address);
    else
      enter(c, address, event == lock_event::acquired);
  }

  /** @brief Whether the lock at `address` is held here (or waited for). */
  [[nodiscard]] bool is_held(std::uintptr_t address) const noexcept {
    const irq_guard<Env> quiet;
    const auto &held = Env::held();
    for (std::size_t i = 0; i < held.count_.get(); ++i)
      if (held.entries_[i].get().address == address)
        return true;
    return false;
  }

  /** @brief For places where no lock may be held: before sleeping, or on the way back to user mode. */
  void expect_none_held() const noexcept {
    const irq_guard<Env> quiet;
    const auto &held = Env::held();
    const std::size_t n = held.count_.get();
    if (n == 0 || held.busy_.get())
      return;
    held.busy_.set(true);
    {
      auto g = graph_.lock();
      const lock_class &c = class_of(*g, held.entries_[n - 1].get().number);
      tell(kind::still_held, c, c);
    }
    held.busy_.set(false);
  }

  /** @brief Whether some code acquired a lock of class `second` while it held one of class `first`. */
  [[nodiscard]] bool has_seen(const lock_class &first, const lock_class &second) const noexcept {
    const std::uint16_t a = first.number_.load(std::memory_order_acquire);
    const std::uint16_t b = second.number_.load(std::memory_order_acquire);
    return a != 0 && b != 0 && a != unknown && b != unknown && seen(a, b);
  }

private:
  /// The number of a class for which there was no room.
  static constexpr std::uint16_t unknown = 0xFFFF;

  template <typename T> struct bits {
    mutable std::atomic<T> value{0};
  };

  /// What is behind the checker's lock. Numbers of classes begin with 1; here they are places in arrays, from 0 on.
  struct graph {
    reloco::array<const lock_class *, Classes> classes{};
    reloco::array<reloco::array<std::uint32_t, words>, Classes> after{}; ///< Without what would close a circle.
    reloco::array<std::uint8_t, Classes> usage{};
    std::size_t count = 0;
    // For searches.
    reloco::array<std::uint16_t, Classes> queue{};
    reloco::array<std::uint16_t, Classes> from{};
    reloco::array<const char *RELOCO_STATIC_STR, Classes> chain{};
    bool full = false;

    [[nodiscard]] bool has(std::size_t a, std::size_t b) const noexcept {
      return (after[a][b / 32] >> (b % 32) & 1) != 0;
    }

    /// Goes from `start` along the order, or against it, to the nearest class that is `target` or has a usage in
    /// `wanted`. `from` then has the way back.
    [[nodiscard]] reloco::optional<std::size_t> search(std::size_t start, bool forward, std::size_t target,
                                                       std::uint8_t wanted) noexcept {
      from.fill(unknown);
      from[start] = static_cast<std::uint16_t>(start);
      queue[0] = static_cast<std::uint16_t>(start);
      std::size_t end = 1;
      for (std::size_t i = 0; i < end; ++i) {
        const std::size_t at = queue[i];
        if (at == target || (usage[at] & wanted) != 0)
          return at;
        for (std::size_t next = 0; next < count; ++next)
          if (from[next] == unknown && (forward ? has(at, next) : has(next, at))) {
            from[next] = static_cast<std::uint16_t>(at);
            queue[end++] = static_cast<std::uint16_t>(next);
          }
      }
      return reloco::nullopt;
    }
    /// Writes the way of the last search into `chain`, from `size` on, beginning with where it began or ended.
    [[nodiscard]] std::size_t write_chain(std::size_t size, std::size_t end, bool from_end) noexcept {
      std::size_t length = 1;
      for (std::size_t at = end; from[at] != at; at = from[at])
        ++length;
      std::size_t i = 0;
      for (std::size_t at = end;; at = from[at], ++i) {
        const std::size_t place = reloco::saturating_sum(size, from_end ? i : length - 1 - i);
        if (place < Classes)
          chain[place] = name(at);
        if (from[at] == at)
          break;
      }
      return std::min<std::size_t>(reloco::saturating_sum(size, length), Classes);
    }
    [[nodiscard]] const char *RELOCO_STATIC_STR name(std::size_t at) const noexcept {
      RELOCO_UNSAFE("classes stay for as long as the program runs, and at < count") { return classes[at]->name(); }
    }
    [[nodiscard]] reloco::span<const char *RELOCO_STATIC_STR const>
    names(std::size_t size) const noexcept RELOCO_LIFETIMEBOUND {
      return reloco::span<const char *RELOCO_STATIC_STR const>(chain).first(size);
    }
  };

  [[nodiscard]] static const lock_class &class_of(const graph &g RELOCO_LIFETIMEBOUND, std::uint16_t number) noexcept {
    RELOCO_ASSERT(number != 0, "lock_order: classes are counted from 1");
    RELOCO_UNSAFE("a lock is only noted as held once its class is there, and that stays") {
      return *g.classes[number - 1U];
    }
  }

  [[nodiscard]] bool seen(std::uint16_t a, std::uint16_t b) const noexcept {
    RELOCO_ASSERT(a != 0 && b != 0, "lock_order: classes are counted from 1");
    return (seen_[a - 1U][(b - 1U) / 32].value.load(std::memory_order_relaxed) >> ((b - 1U) % 32) & 1) != 0;
  }

  void enter(const lock_class &c RELOCO_REQUIRE_STATIC, std::uintptr_t address, bool tried) const noexcept {
    const bool enabled = Env::irqs_enabled();
    const irq_guard<Env> quiet;
    const auto &held = Env::held();
    if (held.busy_.get())
      return;
    const std::uint8_t usage = Env::in_interrupt() ? (tried ? std::uint8_t{0} : in_interrupt)
                               : enabled           ? with_interrupts
                                                   : std::uint8_t{0};
    const std::uint16_t number = c.number_.load(std::memory_order_acquire);
    if (number == unknown)
      return;
    bool news = number == 0 || (usage_[number - 1U].value.load(std::memory_order_relaxed) & usage) != usage;
    const std::size_t n = held.count_.get();
    if (!tried)
      for (std::size_t i = 0; i < n; ++i) {
        const auto e = held.entries_[i].get();
        news = news || (e.number == number ? is_wrong(c, e.address, address) : !seen(e.number, number));
      }
    if (news || n == held.entries_.size())
      learn(c, address, held, usage, tried);
    if (n < held.entries_.size() && c.number_.load(std::memory_order_relaxed) != unknown) {
      held.entries_[n].set({address, c.number_.load(std::memory_order_relaxed)});
      held.count_.set(n + 1);
    }
  }
  /// Whether two locks of the class may not be held like that.
  [[nodiscard]] static bool is_wrong(const lock_class &c, std::uintptr_t held, std::uintptr_t now) noexcept {
    return held == now || c.together() == same_class::never || (c.together() == same_class::by_address && now < held);
  }

  RELOCO_NOINLINE static void tell(kind k, const lock_class &lock, const lock_class &held,
                                   reloco::span<const char *RELOCO_STATIC_STR const> chain = {}) noexcept {
    Env::report(lock_order_report(k, lock, held, chain));
  }

  template <typename Held>
  RELOCO_NOINLINE void learn(const lock_class &c RELOCO_REQUIRE_STATIC, std::uintptr_t address, const Held &held,
                             std::uint8_t usage, bool tried) const noexcept {
    held.busy_.set(true);
    {
      auto g = graph_.lock();
      const std::uint16_t number = number_of(*g, c);
      if (number != unknown) {
        const std::size_t n = held.count_.get();
        if (n == held.entries_.size() && !full_.exchange(true, std::memory_order_relaxed))
          tell(kind::too_many_held, c, c);
        if (!tried)
          for (std::size_t i = 0; i < n; ++i) {
            const auto e = held.entries_[i].get();
            if (e.number != number)
              add(*g, e.number, number);
            else if (is_wrong(c, e.address, address) && !c.reported_.exchange(true, std::memory_order_relaxed))
              tell(e.address == address ? kind::same_lock : kind::same_class_twice, c, c);
          }
        use(*g, number, usage);
      }
    }
    held.busy_.set(false);
  }

  [[nodiscard]] std::uint16_t number_of(graph &g, const lock_class &c RELOCO_REQUIRE_STATIC) const noexcept {
    std::uint16_t number = c.number_.load(std::memory_order_relaxed);
    if (number != 0)
      return number;
    if (g.count == Classes) {
      number = unknown;
      if (!g.full)
        tell(kind::too_many_classes, c, c);
      g.full = true;
    } else {
      RELOCO_UNSAFE("a class stays for as long as the program runs") {
        g.classes[g.count] = reloco::unsafe_unbound(&c);
      }
      number = static_cast<std::uint16_t>(++g.count);
    }
    c.number_.store(number, std::memory_order_release);
    return number;
  }

  /// `second` was acquired with `first` held.
  RELOCO_NOINLINE void add(graph &g, std::uint16_t first, std::uint16_t second) const noexcept {
    RELOCO_ASSERT(first != 0 && second != 0, "lock_order: classes are counted from 1");
    if (seen(first, second))
      return;
    const std::size_t a = first - 1U, b = second - 1U;
    seen_[a][b / 32].value.fetch_or(1U << (b % 32), std::memory_order_relaxed);
    if (g.search(b, true, a, 0)) {
      const std::size_t size = g.write_chain(0, a, false);
      tell(kind::inversion, class_of(g, second), class_of(g, first), g.names(size));
      return;
    }
    g.after[a][b / 32] |= 1U << (b % 32);
    // Does it connect a lock that a handler takes with one that is held with interrupts enabled?
    const auto begin = g.search(a, false, Classes, in_interrupt);
    if (!begin)
      return;
    const std::size_t middle = g.write_chain(0, *begin, true);
    if (const auto end = g.search(b, true, Classes, with_interrupts)) {
      const std::size_t size = g.write_chain(middle, *end, false);
      report_interrupt(g, *begin, *end, size);
    }
  }

  /// A class is taken in a way that it was not before.
  RELOCO_NOINLINE void use(graph &g, std::uint16_t number, std::uint8_t usage) const noexcept {
    RELOCO_ASSERT(number != 0, "lock_order: classes are counted from 1");
    const std::size_t at = number - 1U;
    const auto added = static_cast<std::uint8_t>(usage & ~g.usage[at]);
    if (added == 0)
      return;
    g.usage[at] = static_cast<std::uint8_t>(g.usage[at] | added);
    usage_[at].value.store(g.usage[at], std::memory_order_relaxed);
    const bool forward = added == in_interrupt;
    if (const auto other = g.search(at, forward, Classes, forward ? with_interrupts : in_interrupt)) {
      const std::size_t size = g.write_chain(0, *other, !forward);
      report_interrupt(g, forward ? at : *other, forward ? *other : at, size);
    }
  }
  void report_interrupt(const graph &g, std::size_t first, std::size_t last, std::size_t size) const noexcept {
    tell(kind::interrupt, class_of(g, static_cast<std::uint16_t>(last + 1)),
         class_of(g, static_cast<std::uint16_t>(first + 1)), g.names(size));
  }

  /// What was looked at already, whether it was right or not. Also read without the lock.
  reloco::array<reloco::array<bits<std::uint32_t>, words>, Classes> seen_{};
  reloco::array<bits<std::uint8_t>, Classes> usage_{};
  mutable std::atomic<bool> full_{false};
  reloco::guarded_mutex<graph, reloco::spin_lock> graph_{};
};

/** @brief `Traits` for a lock, with `Order` (a `lock_order`) following it as one of `Class` (a `lock_class`). */
template <typename Traits, const auto &Order, const lock_class &Class> struct ordered_traits : Traits {
  template <typename Lock> static void lock_event(const Lock &self, sync::lock_event event) noexcept {
    RELOCO_UNSAFE("only the address is used") { Order.note(event, Class, reinterpret_cast<std::uintptr_t>(&self)); }
  }
};

} // namespace structo::sync

/// A CPU or thread uses only its own, with interrupts disabled.
template <std::size_t Depth>
struct RELOCO_UNSAFE(
    "each has one user: lock_order takes the one of the CPU or thread it runs on, as Env promises, and "
    "with interrupts disabled") reloco::is_sync<structo::sync::held_locks<Depth>> : std::true_type {};

/// Its raw pointers are to classes, which stay and are Sync.
template <typename Env, std::size_t Classes>
struct RELOCO_UNSAFE("what is not atomic is behind its spin lock, and only refers to classes, which are Sync and stay")
    reloco::is_sync<structo::sync::lock_order<Env, Classes>> : std::true_type {};

namespace microfmt {

/** @brief Some lines, as in `BUG: lock order: "b" acquired with "a" held ...`. */
template <> struct formatter<structo::sync::lock_order_report> {
  constexpr void parse(format_parse_context &) noexcept {}

  void format(const structo::sync::lock_order_report &r, const sink &out) const noexcept {
    using kind = structo::sync::lock_order_report::kind;
    out.write("BUG: lock order: \"");
    out.write(reloco::string_view(r.lock().name()));
    switch (r.what()) {
    case kind::inversion:
      microfmt::format_to(out, "\" acquired with \"{}\" held, elsewhere the other way round: ", r.held().name());
      chain(r, out);
      break;
    case kind::interrupt:
      microfmt::format_to(out, "\" held with interrupts enabled, and a handler takes \"{}\": ", r.held().name());
      chain(r, out);
      break;
    case kind::same_lock:
      out.write("\" acquired by who holds it");
      break;
    case kind::same_class_twice:
      out.write("\" acquired with another one of its class held");
      break;
    case kind::still_held:
      out.write("\" still held where no lock may be");
      break;
    case kind::too_many_held:
      out.write("\" and more locks held than there is room for");
      break;
    case kind::too_many_classes:
      out.write("\" not followed: more classes than there is room for");
      break;
    }
  }

private:
  static void chain(const structo::sync::lock_order_report &r, const sink &out) noexcept {
    for (std::size_t i = 0; i < r.chain().size(); ++i) {
      if (i != 0)
        out.write(" -> ");
      RELOCO_UNSAFE("lock names are NUL-terminated constants") { out.write(reloco::string_view(r.chain()[i])); }
    }
  }
};

} // namespace microfmt
