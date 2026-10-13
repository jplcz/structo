# `lock_guards.hpp` — uniform guards, proof tokens and call wrappers

Every locker in `structo::sync` offers the same three facilities, so code can switch lock types without
changing its shape:

| Facility | Raw spin locks (`kernel_`/`ticket_`/`queue_`/`rw_`/`queue_rw_spin_lock`) | `irq_spin_lock`, `irq_rw_spin_lock`, `guarded_spin_mutex`, `guarded_rw_spin_mutex` |
|---|---|---|
| RAII guard | `scoped_lock()`, `scoped_read_lock()`, `scoped_write_lock()` | `lock()`, `read_lock()`, `write_lock()` |
| Proof token | `guard.token()` → `lock_held_token` | `guard.token()` → the `IrqLocker`'s token (`critical_section_token`, `preemption_disabled_token`, `spinlock_entered_token`); `lock_held_token` when a guarded mutex uses the default `no_irq_locker` |
| Call wrapper | `with_lock(f)`, `with_read_lock(f)`, `with_write_lock(f)` | same names; guarded mutexes also pass the protected value |

Queue-based locks need a caller-owned `node`: guards take it (`scoped_lock(node &)`), while `with_*` create
one internally. Reader sides never take a node.

## API

- `lock_held_token` — zero-sized proof that a spin lock is held (and thus atomic context). Callees demand it
  by value. Minted only by the guards (and `no_irq_locker`); valid while the guard lives.
- `spin_guard<Lock>`, `spin_read_guard<Lock>`, `spin_write_guard<Lock>` — non-copyable, non-movable RAII
  guards obtained from the `scoped_*()` members (guaranteed elision). They are `RELOCO_ATOMIC_SCOPE`, so
  `reloco-atomic-context` flags sleeping calls made while one is alive.
- `with_*` callbacks are `RELOCO_ATOMIC_CALLBACK`; the callable may take `()`, `(token)`, or for guarded
  mutexes `(value)` / `(value, token)` (first match wins).

## Example

```cpp
#include <structo/sync/kernel_spin_lock.hpp>
#include <structo/sync/lock_guards.hpp>

using lock_t = structo::sync::kernel_spin_lock<my_traits>;

// A callee that must only run while some spin lock is held. Taking the token by value
// makes "caller holds a lock" a compile-time requirement (the token cannot be forged).
void touch_run_queue(structo::sync::lock_held_token held);

void guard_style(lock_t &lock) {
  auto g = lock.scoped_lock();   // acquires now, releases when `g` leaves scope
  touch_run_queue(g.token());    // proof that the lock is held
}

int callback_style(lock_t &lock) {
  // The callable runs with the lock held; its return value is forwarded unchanged.
  // Taking `lock_held_token` is optional - `[] { ... }` works too.
  return lock.with_lock([](structo::sync::lock_held_token held) {
    touch_run_queue(held);
    return 42;
  });
}

// Queue lock: the guard needs a caller-owned node (must outlive the guard);
// with_lock() supplies its own.
void queue_style(queue_lock_t &q) {
  queue_lock_t::node n;          // per-acquisition queue node
  auto g = q.scoped_lock(n);
}
```

Guarded mutexes pass the protected value too:

```cpp
// `v` is the protected int, `cs` proves interrupts are masked (IrqLocker = irq_guard).
gm.with_lock([](int &v, structo::sync::critical_section_token cs) { ++v; });
```

## Integration with `reloco-atomic-context`

The raw locks' `lock`/`read_lock`/`write_lock` are `RELOCO_ENTER_ATOMIC` and the `unlock` variants
`RELOCO_LEAVE_ATOMIC`; the guards are `RELOCO_ATOMIC_SCOPE`; tokens are `RELOCO_ATOMIC_TOKEN`; so functions
taking a token are analysed as atomic from the first statement. See reloco's `docs/atomic-context.md`.
