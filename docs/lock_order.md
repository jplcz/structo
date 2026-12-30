<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Finding deadlocks (`sync/lock_order.hpp`)

`lock_order` notes which locks are held when another one is acquired, as Linux's lockdep and FreeBSD's WITNESS do, and
reports orders that can deadlock. For that, the deadlock need not happen: each of the code paths has to run once, on any
CPU, at any time.

```text
BUG: lock order: "inode" acquired with "journal" held, elsewhere the other way round: inode -> page cache -> journal
BUG: lock order: "run queue" held with interrupts enabled, and a handler takes "timer": timer -> run queue
```

```cpp
#include <structo/sync/lock_order.hpp>

struct kernel_env {
  using flags_type = std::uint32_t;                                  // as for irq_guard
  static flags_type hw_save_irqs() noexcept;
  static void hw_restore_irqs(flags_type) noexcept;
  static bool irqs_enabled() noexcept;
  static bool in_interrupt() noexcept;                               // in a handler of an interrupt
  static const structo::sync::held_locks<> &held() noexcept { return this_cpu().held; }
  static void report(const structo::sync::lock_order_report &r) noexcept { log("{}\n", r); backtrace(); }
};
inline const structo::sync::lock_order<kernel_env> order;

inline const structo::sync::lock_class timer_class{"timer"};
using timer_lock = structo::sync::kernel_spin_lock<
    structo::sync::ordered_traits<kernel_lock_traits, order, timer_class>>;
```

In a release build use `kernel_lock_traits` alone: nothing is left of it then.

`ordered_traits` works for `kernel_spin_lock`, `ticket_spin_lock`, `queue_spin_lock`, `rw_spin_lock`,
`queue_rw_spin_lock`, and what is built on them (`irq_spin_lock`, `guarded_spin_mutex`). Other locks call
`order.acquiring(timer_class, address)`, `acquired` and `releasing` themselves. `held()` is that of the CPU for locks
that cannot be preempted. Locks that sleep need one for each thread, and a `lock_order` of their own.

## Classes

Not single locks have a place in the order but their classes: "the lock of a run queue". What holds for two locks of
one class is said by the class:

| `same_class` | |
|---|---|
| `never` (default) | Two of them are never held together |
| `by_address` | They are, and the one with the lower address comes first |
| `any_order` | They are, and something else keeps the order; it is not checked |

`lock_order<Env, Classes>` has room for 128 classes unless told otherwise, and needs a quarter of the square of that
in bytes (4 KiB), and little more.

## What it reports

Each of these once, by calling `Env::report` with interrupts disabled. That must not sleep; locks that it takes are not
followed.

| `lock_order_report::kind` | |
|---|---|
| `inversion` | The other order was seen before. `chain()` has it |
| `interrupt` | A lock that a handler takes, and one that is held with interrupts enabled are the ends of `chain()`, or are the same |
| `same_lock` | Acquired by who holds it |
| `same_class_twice` | Against `same_class` |
| `still_held` | `expect_none_held()`, for example on the way back to user mode, has found one |
| `too_many_held`, `too_many_classes` | There is no room; what follows is not seen |

- `try_lock` cannot deadlock, and so may be against the order. What is acquired after it can.
- Readers count as writers: in structo's reader/writer locks a reader waits for a writer that waits, so two readers can
  deadlock with its help.
- An order that was reported does not become part of what is known.
- It does not see that interrupts are enabled while a lock is held that was taken with them disabled.
