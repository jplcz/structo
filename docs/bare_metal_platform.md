<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `structo::io::bare_metal_platform`

`include/structo/io/bare_metal_platform.hpp`

A `reloco::io` reactor platform (see `reloco/docs/io-reactor.md`) for a
microcontroller or a bare-metal image with no OS. Interrupt handlers signal
readiness. Between events the loop sleeps in a wait-for-interrupt. The
reactor's watches, timers, completions and strands, and everything built on
them, run unchanged.

You describe the board in one OS traits struct:

```cpp
struct board_os {
  using irq_flags = std::uint32_t;
  static reloco::instant now() noexcept;               // monotonic, from a hardware counter
  static irq_flags save_irqs() noexcept;               // mask interrupts, return the old state
  static void restore_irqs(irq_flags f) noexcept;      // put it back
  static void wait_for_interrupt() noexcept;           // called masked; returns once one is pending
  static void arm_wakeup(reloco::instant at) noexcept; // optional: a one-shot timer interrupt
  static void disarm_wakeup() noexcept;                // optional, with arm_wakeup
};

using reactor = reloco::io::basic_reactor<structo::io::bare_metal_platform<board_os>>;
```

To make it the build's `reloco::io::reactor`, define
`RELOCO_IO_PLATFORM=structo::io::bare_metal_platform<board_os>` and declare
`board_os` before `<reloco/io/platform.hpp>` is included. Code written for the
default reactor, such as microview's `io_driver`, then runs on the board as it
is.

## Sources: `irq_source<OsTraits>`

An `irq_source` is the wait object a watch is armed on (`w.arm(r, &src,
interest::readable())`). It holds level-triggered readiness:

- `set(events)` adds `events` to the readiness and wakes the hooked watches
  that asked for them.
- `clear(events)` removes them.
- `pulse(events)` wakes without changing the readiness, for a one-off event.

You can call all three from interrupt handlers and from the loop. A typical
receive handler calls `set(readable)`. The watch's callback then drains the
FIFO and calls `clear(readable)`. One source can serve several watches. Its
list of watches is linked and unlinked only with interrupts masked, and the
reactor guarantees that `detach` is synchronous. A source must outlive the
watches armed on it.

## How the loop sleeps

The platform follows these steps in `wait(deadline)`:

1. It returns at once if work was posted (`interrupt()`) or the deadline has
   passed.
2. It masks interrupts and checks again. If there is still nothing to do, it
   arms the wakeup timer for the deadline (when the traits provide one) and
   calls `wait_for_interrupt()`.
3. It disarms the timer and restores the mask. The pending handler runs at
   this point, and the reactor then sees what it signalled.

The check in step 2 is made with interrupts masked, and an interrupt raised
during the check stays pending, so `wait_for_interrupt` returns at once.
Cortex-M and RISC-V `wfi` behave exactly that way. On x86 the sequence is
`sti; hlt; cli`, and on AVR it is `sei; sleep; cli`.

`interrupt()` only sets a flag. The interrupt that called it has already
woken the CPU.

Without `arm_wakeup`, timers rely on a periodic interrupt (a tick). The loop
checks the time after every wakeup, so a timer fires at the first tick after
it is due. With no tick at all, a timer would only fire at the next
unrelated interrupt.

## Limits

- Single-threaded reactors only. There are no locks to offer
  `multi_threaded`.
- On a multi-core part where other cores signal sources too,
  `save_irqs`/`restore_irqs` must also take a spinlock.
- `watch_base::notify` uses lock-free atomics. The target needs them
  (Cortex-M3 and later, RISC-V with the A extension), or the toolchain must
  supply them.
- `run()` sleeps. `poll()` never does, which suits a superloop that does
  other work between passes.

## Testing

`tests/test_bare_metal_platform.cpp` simulates a CPU with an interrupt mask,
handlers that stay pending while masked and a WFI that sleeps until one is
pending. The tests cover:

- wakeups from handlers;
- an interrupt raised during the check, which must not be lost;
- the wakeup timer;
- a tick-only board;
- `post` from a handler;
- level readiness.
