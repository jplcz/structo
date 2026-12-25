// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A toy "callout subsystem" demonstrating `structo::callout` end-to-end:
// a single-core, deadline-ordered `reloco::c_tailq` of intrusive
// `hook_type` links -- not a real timer wheel, not thread/interrupt-safe,
// and not part of the public `structo` API -- that implements the two
// mandatory `callout` subsystem operations (`submit`/`cancel`) over a
// simulated software clock driven entirely by `advance_to()`, standing
// in for whatever would otherwise drive it on real hardware (a periodic
// timer interrupt, a hardware timer wheel's own expiry IRQ, ...).
//
// This is exactly what `callout.hpp`'s optional `Subsystem::hook_type`
// customization point exists for: `hook_type` is embedded directly
// inside every `async_kernel_object<toy_callout_scheduler, N>` (at a
// fixed, `N`-independent sub-object address), so a *single*
// `reloco::c_tailq<hook_type, &hook_type::link>` can intrusively link
// together every live `callout<toy_callout_scheduler, N>` -- for any
// mix of `N` -- with zero allocation and no fixed slot-count limit,
// `TAILQ_REMOVE`-style O(1) `cancel`. A real subsystem would replace the
// single sorted queue below with actual wheel buckets; the intrusive-
// hook technique is the same either way.

#include <structo/callout.hpp>

#include <microfmt/sinks/stdio.hpp>
#include <reloco/cell.hpp>
#include <reloco/intrusive_c_tailq.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

namespace {

using reloco::duration;
using reloco::result;

// A single-core, intrusively-linked, deadline-ordered queue standing in
// for a real timer wheel. "Single-core" here means exactly one logical
// scheduler for the whole program (a `static` singleton), matching a toy
// single-core kernel's single timer-interrupt context -- not safe to
// `submit`/`cancel` concurrently with `advance_to()` from another core
// without external locking, exactly like `async_kernel_object`/`callout`
// themselves document.
class toy_callout_scheduler {
public:
  // `Subsystem::hook_type`: the intrusive link `callout.hpp` embeds
  // inside every `async_kernel_object<toy_callout_scheduler, N>`, laid
  // out exactly like a `TAILQ_ENTRY(hook_type)` (see
  // `intrusive_c_tailq.hpp`), plus the type-erased "who to fire, and
  // how" this scheduler needs per entry.
  struct hook_type {
    struct {
      hook_type *next = nullptr;
      hook_type **prev = nullptr;
    } link;
    void *obj = nullptr;
    void (*fire)(void *) noexcept = nullptr;
    duration deadline{};
  };

  // The two mandatory `callout` subsystem operations -- see
  // `callout.hpp`'s file-level docs for the exact contract. `Obj` is
  // whatever `async_kernel_object<toy_callout_scheduler, N>` the owning
  // `callout<toy_callout_scheduler, N>` wraps; `self.hook()` is reachable
  // only from here (`friend Traits` in `async_kernel_object.hpp`).
  template <typename Obj> static result<void> submit(Obj &self, duration period) noexcept {
    RELOCO_UNSAFE("callout.hpp's contract: self is not queued and stays in place until it fires or is cancelled, "
                  "so the hook may link it and point back at it; only the one timer context touches the queue") {
      // The type-erased owner first: `self.hook()` then borrows `self` until the hook is filled in (as Rust's
      // `let obj = self as *mut _ as *mut c_void; let h = self.hook();`).
      // The static queue keeps the hook, and through it the owner, from here until it fires or is cancelled: this
      // contract's span, no borrow's. Both lifetimes are detached by name (Rust's lifetime transmute into a `static`
      // list).
      void *const obj = reloco::unsafe_unbound(static_cast<void *>(&self));
      hook_type &h = *reloco::unsafe_unbound(reloco::optional<hook_type &>(self.hook()));
      h.obj = obj;
      h.fire = [](void *ctx) noexcept { static_cast<Obj *>(ctx)->fire(); };
      h.deadline = now_ + period;

      // Keep the queue sorted ascending by deadline (an O(n) insertion
      // scan -- a real timer wheel would bucket by deadline instead of
      // sorting a flat list): splice `h` in right before the first entry
      // due no earlier than it.
      // The queue through its address (Rust 2024's `&raw mut PENDING`): no reference to the mutable static.
      auto *const queue = &pending_;
      for (auto &existing : *queue) {
        if (h.deadline < existing.deadline) {
          queue->insert_before(existing, h);
          return {};
        }
      }
      queue->push_back(h);
    }
    return {};
  }

  template <typename Obj> static result<void> cancel(Obj &self) noexcept {
    // O(1): `TAILQ_REMOVE`-equivalent, no scan needed -- the whole point
    // of an intrusive link over the flat-array/pointer-scan alternative.
    RELOCO_UNSAFE("callout.hpp cancels only a submitted entry, which is linked into this queue; only the one timer "
                  "context touches the queue") {
      (&pending_)->remove(self.hook());
    }
    return {};
  }

  // Advances the simulated clock to @p now and fires every entry whose
  // deadline has elapsed, in deadline order. Each entry is popped off
  // the front -- unlinking it -- *before* firing (mirroring
  // `async_kernel_object::fire` itself already having atomically claimed
  // `pending`), so a callback re-arming itself (e.g. via
  // `callout::reset_periodic`) safely re-inserts the same, already-
  // unlinked `hook_type` rather than racing this loop.
  static void advance_to(duration now) noexcept {
    RELOCO_UNSAFE("queued hooks belong to live, pinned callouts (submit's contract), and obj/fire were set together "
                  "for the owner's type; only the one timer context touches the queue") {
      now_ = now;
      auto *const queue = &pending_;
      while (!queue->empty() && queue->front()->deadline <= now_) {
        hook_type *h = queue->pop_front();
        h->fire(h->obj);
      }
    }
  }

private:
  static inline reloco::c_tailq<hook_type, &hook_type::link> pending_{};
  static inline duration now_{};
};

using toy_callout = structo::callout<toy_callout_scheduler>;

} // namespace

int main() {
  // Declared first, so it outlives the callout whose callback counts into it; a cell, so the callback and main
  // share it (Rust's `Cell<i32>` behind `&`).
  const reloco::cell<int> heartbeat_count{0};
  toy_callout heartbeat;
  toy_callout one_shot;

  // Periodic: re-arms itself every 10ms until `stop()`/`deactivate()`.
  (void)heartbeat.reset_periodic(duration::from_millis(10), [&heartbeat_count](toy_callout &) noexcept {
    heartbeat_count.set(heartbeat_count.get() + 1);
    microfmt::println("heartbeat #{}", heartbeat_count.get());
  });

  // One-shot: fires exactly once, then stays idle (not re-armed).
  (void)one_shot.reset(duration::from_millis(25), [](toy_callout &) noexcept { microfmt::println("one-shot fired"); });

  // Drive the simulated clock forward in 5ms steps, standing in for
  // whatever real timer interrupt would call `advance_to()` on actual
  // hardware.
  for (std::uint64_t ms = 5; ms <= 40; ms += 5) {
    microfmt::println("-- t={}ms --", ms);
    toy_callout_scheduler::advance_to(duration::from_millis(ms));
  }

  (void)heartbeat.drain(); // safe to let `heartbeat`/`one_shot` go out of scope afterwards
  (void)one_shot.drain();

  microfmt::println("total heartbeats: {}", heartbeat_count.get());
  return 0;
}
