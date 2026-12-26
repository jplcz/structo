// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file bare_metal_platform.hpp
 * @brief `structo::io::bare_metal_platform<OsTraits>`: a `reloco::io` reactor platform for a microcontroller or a
 * bare-metal image, with no OS: readiness comes from interrupt handlers, the loop sleeps in a wait-for-interrupt.
 *
 * @code
 * struct board_os {
 *   using irq_flags = std::uint32_t;
 *   static reloco::instant now() noexcept;             // from a free-running hardware counter
 *   static irq_flags save_irqs() noexcept;             // mask interrupts, return the previous state
 *   static void restore_irqs(irq_flags f) noexcept;    // put it back
 *   static void wait_for_interrupt() noexcept;         // called masked; sleep until one is pending
 *   static void arm_wakeup(reloco::instant at) noexcept; // optional: a timer interrupt at `at`
 *   static void disarm_wakeup() noexcept;                // optional, with arm_wakeup
 * };
 * using reactor = reloco::io::basic_reactor<structo::io::bare_metal_platform<board_os>>;
 *
 * structo::io::irq_source<board_os> uart_rx;           // signalled by the UART's interrupt handler
 * reactor r;
 * (void)r.open();
 * reactor::watch w;
 * w.on_ready([&](reloco::io::io_events) noexcept { drain_the_uart(); uart_rx.clear(reloco::io::io_events::readable());
 * }); (void)w.arm(r, &uart_rx, reloco::io::interest::readable()); (void)r.run(); // sleeps in wait_for_interrupt
 * between events
 *
 * extern "C" void uart_irq_handler() { uart_rx.set(reloco::io::io_events::readable()); }
 * @endcode
 *
 * Or make it the default reactor of the build, so code written for `reloco::io::reactor` (microview's `io_driver`
 * and `application::run`, say) runs on the board unchanged:
 * `-DRELOCO_IO_PLATFORM=structo::io::bare_metal_platform<board_os>`, with `board_os` declared before
 * `<reloco/io/platform.hpp>` is included: `-DRELOCO_IO_PLATFORM_HEADER='"board_os.hpp"'` has it include the header
 * that declares it (which includes this one). structo's boot loader components run on that reactor.
 *
 * ## The OS traits
 *
 * - `now()`: a monotonic `reloco::instant`. Timers and deadlines use it.
 * - `save_irqs()` / `restore_irqs(flags)`: the same pair `structo::sync::irq_guard` takes (under the names
 *   `hw_save_irqs` / `hw_restore_irqs`), masking the interrupts that signal sources. On a multi-core part whose
 *   other cores signal sources too, the pair must also exclude them (take a spinlock).
 * - `wait_for_interrupt()`: called with interrupts masked; returns, still masked, once an interrupt is pending (at
 *   once if one already is). Cortex-M and RISC-V `wfi` do exactly that; on x86 it is `sti; hlt; cli`, on AVR
 *   `sei; sleep; cli`. The handler then runs when the reactor restores the mask. A wakeup between the check and the
 *   sleep is not lost: the check is made with interrupts masked, and the pending interrupt ends the sleep.
 * - `arm_wakeup(at)` and `disarm_wakeup()`, optional: a one-shot timer interrupt at `at`, armed before a sleep
 *   with a deadline and disarmed after. Without them the loop needs some periodic interrupt (a tick) to wake for
 *   its timers: it rechecks the time after every wakeup, so timers fire at the first tick after they are due.
 *
 * ## Sources
 *
 * `irq_source<OsTraits>` is the wait object: level-triggered readiness (`set`, `clear`, `pulse`) that interrupt
 * handlers and the main loop may change. Its list of hooked watches is changed only with interrupts masked, so a
 * handler never sees it half-linked. One source can serve several watches.
 *
 * ## Limits
 *
 * Single-threaded reactors only (`basic_reactor<bare_metal_platform<T>>`); there are no locks to offer
 * `multi_threaded`. The reactor's `notify` uses lock-free atomics: the target needs them (Cortex-M3 and later,
 * RISC-V with the A extension) or a toolchain that supplies them. `run()` sleeps; `poll()` never does, for a
 * superloop that does other work between passes.
 */

#include <reloco/io/reactor.hpp>

#include <reloco/cell.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/instant.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/value_ptr.hpp>

#include <atomic>
#include <memory>
#include <type_traits>
#include <utility>

namespace structo::io {

template <typename OsTraits> class irq_source;

namespace detail {

template <typename T, typename = void> struct has_wakeup_timer : std::false_type {};
template <typename T>
struct has_wakeup_timer<T, std::void_t<decltype(T::arm_wakeup(reloco::instant())), decltype(T::disarm_wakeup())>>
    : std::true_type {};

/** @brief Masks interrupts for its lifetime. */
template <typename OsTraits> class irq_mask {
public:
  irq_mask() noexcept : flags_(OsTraits::save_irqs()) {}
  ~irq_mask() { OsTraits::restore_irqs(flags_); }
  irq_mask(const irq_mask &) = delete;
  irq_mask &operator=(const irq_mask &) = delete;
  irq_mask(irq_mask &&) = delete;
  irq_mask &operator=(irq_mask &&) = delete;

private:
  typename OsTraits::irq_flags flags_;
};

} // namespace detail

/** @brief The `reloco::io` platform for a system with no OS; see the file's documentation. */
template <typename OsTraits> struct bare_metal_platform {
  using source_type = reloco::value_ptr<const irq_source<OsTraits>>;
  static constexpr bool delivers_in_wait = false; // sources call notify(); wait() only sleeps
  static constexpr bool concurrent_control = true;
  /** @brief Whether the traits give a wakeup timer (else a periodic interrupt must wake the loop for timers). */
  static constexpr bool has_wakeup_timer = detail::has_wakeup_timer<OsTraits>::value;

  struct backend_type {
    std::atomic<bool> pending{false}; // interrupt() came: the next wait returns at once
  };

  /** @brief A watch's hook into a source: an entry of the source's list. */
  struct RELOCO_POINTER watch_data {
    // NOLINTNEXTLINE(reloco-pointer-annotation): an intrusive list entry, linked with interrupts masked.
    watch_data *next{nullptr};
    reloco::value_ptr<reloco::io::watch_base> watch{};
    reloco::value_ptr<const irq_source<OsTraits>> source{};
    reloco::io::interest wanted{};
  };

  static reloco::result<void> open(backend_type &b) noexcept {
    b.pending.store(false, std::memory_order_relaxed);
    return {};
  }
  static void close(backend_type &) noexcept {}
  static reloco::instant now(backend_type &) noexcept { return OsTraits::now(); }

  static reloco::result<void> wait(backend_type &b, const reloco::optional<reloco::instant> &deadline) noexcept {
    if (b.pending.exchange(false, std::memory_order_acquire)) {
      return {};
    }
    if (deadline.has_value() && OsTraits::now() >= *deadline) {
      return {};
    }
    {
      const detail::irq_mask<OsTraits> masked;
      // Checked with interrupts masked: an interrupt from here on stays pending and ends the sleep.
      if (!b.pending.load(std::memory_order_acquire)) {
        if constexpr (has_wakeup_timer) {
          if (deadline.has_value()) {
            OsTraits::arm_wakeup(*deadline);
          }
        }
        OsTraits::wait_for_interrupt();
        if constexpr (has_wakeup_timer) {
          if (deadline.has_value()) {
            OsTraits::disarm_wakeup();
          }
        }
      }
    } // the pending interrupt's handler runs here
    b.pending.exchange(false, std::memory_order_acq_rel);
    return {};
  }

  /** @brief From an interrupt handler or the loop itself: the CPU is awake either way, so a flag is enough. */
  static void interrupt(backend_type &b) noexcept { b.pending.store(true, std::memory_order_release); }

  template <typename Watch>
  static reloco::result<void> attach(backend_type &, Watch &w, source_type source RELOCO_LIFETIME_CAPTURE_BY(w),
                                     reloco::io::interest what, reloco::io::trigger) noexcept;
  template <typename Watch>
  static reloco::result<void> modify(backend_type &, Watch &w, reloco::io::interest what, reloco::io::trigger) noexcept;
  template <typename Watch> static void detach(backend_type &, Watch &w) noexcept;
  template <typename Watch> static void repoll(backend_type &, Watch &w) noexcept;
};

/**
 * @brief A wait object for `bare_metal_platform`: level-triggered readiness that wakes the watches hooked onto it.
 * `set`, `clear` and `pulse` may be called from interrupt handlers and from the loop, through shared access (Rust:
 * `&self` over `critical_section::Mutex<Cell<_>>`): its state changes only with interrupts masked.
 */
template <typename OsTraits>
class RELOCO_SYNC RELOCO_UNSAFE("the platform runs on one CPU, and the state changes only with interrupts masked: a "
                                "critical section, which handlers cannot enter meanwhile") irq_source {
  using platform = bare_metal_platform<OsTraits>;
  using entry = typename platform::watch_data;

public:
  irq_source() noexcept = default;
  irq_source(const irq_source &) = delete;
  irq_source &operator=(const irq_source &) = delete;
  irq_source(irq_source &&) = delete;
  irq_source &operator=(irq_source &&) = delete;
  ~irq_source() { RELOCO_ASSERT(first_.get() == nullptr, "io: irq_source destroyed with watches attached"); }

  /** @brief Adds @p events to the readiness and wakes the hooked watches that asked for one of them. */
  void set(reloco::io::io_events events) const noexcept {
    const detail::irq_mask<OsTraits> masked;
    reloco::io::io_events now = state_.get();
    now |= events;
    state_.set(now);
    wake(events);
  }
  /** @brief Removes @p events from the readiness (no wakeup: it went away). */
  void clear(reloco::io::io_events events) const noexcept {
    const detail::irq_mask<OsTraits> masked;
    state_.set(state_.get().without(events));
  }
  /** @brief Wakes the hooked watches with @p events without changing the readiness (an edge, a one-off event). */
  void pulse(reloco::io::io_events events) const noexcept {
    const detail::irq_mask<OsTraits> masked;
    wake(events);
  }

  [[nodiscard]] reloco::io::io_events state() const noexcept {
    const detail::irq_mask<OsTraits> masked;
    return state_.get();
  }

private:
  friend struct bare_metal_platform<OsTraits>;

  // With interrupts masked.
  void wake(reloco::io::io_events events) const noexcept {
    RELOCO_UNSAFE("every hooked entry is a pinned node that unhooks itself before it goes away, with interrupts "
                  "masked as now, and its watch is the live watch it belongs to") {
      for (entry *e = first_.get(); e != nullptr; e = e->next) {
        if (reloco::io::io_events::filter(events, e->wanted).any_of(events)) {
          e->watch->notify(events);
        }
      }
    }
  }

  // Both with interrupts masked.
  void hook(entry &e RELOCO_LIFETIME_CAPTURE_BY_THIS) const noexcept {
    RELOCO_UNSAFE("e is a pinned node, linked nowhere yet, that unhooks itself before it goes away") {
      e.next = first_.get();
      first_.set(&e);
    }
  }
  void unhook(entry &e) const noexcept {
    RELOCO_UNSAFE("every hooked entry is a pinned node that unhooks itself before it goes away, and the list is only "
                  "walked with interrupts masked: each link points at first_ or a live entry's next") {
      for (entry **link = first_.as_ptr(); *link != nullptr; link = &(*link)->next) {
        if (*link == &e) {
          *link = e.next;
          e.next = nullptr;
          return;
        }
      }
    }
  }
  // The head of an intrusive list of pinned entries, linked with interrupts masked.
  reloco::cell<entry *> first_{nullptr};
  reloco::cell<reloco::io::io_events> state_{};
};

template <typename OsTraits>
template <typename Watch>
reloco::result<void> bare_metal_platform<OsTraits>::attach(backend_type &, Watch &w,
                                                           source_type source RELOCO_LIFETIME_CAPTURE_BY(w),
                                                           reloco::io::interest what, reloco::io::trigger) noexcept {
  if (!source) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  RELOCO_UNSAFE("the watch's data is part of w, which does not move: the link back to it dies with it") {
    reloco::io::watch_base *const self = std::addressof(static_cast<reloco::io::watch_base &>(w));
    w.platform_data().watch = self;
  }
  watch_data &d = w.platform_data();
  const detail::irq_mask<OsTraits> masked;
  d.source = source;
  d.wanted = what;
  reloco::io::io_events ready{};
  RELOCO_UNSAFE("the source outlives the watches hooked onto it (it asserts none is left when it goes)") {
    source->hook(d);
    ready = reloco::io::io_events::filter(source->state_.get(), what);
  }
  if (!ready.empty()) {
    w.notify(ready); // already ready: level semantics
  }
  return {};
}

template <typename OsTraits>
template <typename Watch>
reloco::result<void> bare_metal_platform<OsTraits>::modify(backend_type &, Watch &w, reloco::io::interest what,
                                                           reloco::io::trigger) noexcept {
  watch_data &d = w.platform_data();
  const detail::irq_mask<OsTraits> masked;
  d.wanted = what;
  reloco::io::io_events ready{};
  RELOCO_UNSAFE("the source outlives the watches hooked onto it (it asserts none is left when it goes)") {
    ready = reloco::io::io_events::filter(d.source->state_.get(), what);
  }
  if (!ready.empty()) {
    w.notify(ready);
  }
  return {};
}

template <typename OsTraits>
template <typename Watch>
void bare_metal_platform<OsTraits>::detach(backend_type &, Watch &w) noexcept {
  watch_data &d = w.platform_data();
  const detail::irq_mask<OsTraits> masked; // a handler cannot be walking the list: detach is synchronous
  const reloco::value_ptr<const irq_source<OsTraits>> source = std::exchange(d.source, nullptr);
  if (source) {
    RELOCO_UNSAFE("the source outlives the watches hooked onto it (it asserts none is left when it goes)") {
      source->unhook(d);
    }
  }
  d.watch = nullptr;
}

template <typename OsTraits>
template <typename Watch>
void bare_metal_platform<OsTraits>::repoll(backend_type &, Watch &w) noexcept {
  watch_data &d = w.platform_data();
  reloco::io::io_events ready{};
  {
    const detail::irq_mask<OsTraits> masked;
    RELOCO_UNSAFE("the source outlives the watches hooked onto it (it asserts none is left when it goes)") {
      ready = reloco::io::io_events::filter(d.source->state_.get(), d.wanted);
    }
  }
  if (!ready.empty()) {
    w.deliver(ready);
  }
}

} // namespace structo::io
