<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Arm Generic Timer: `generic_timer`, `generic_counter`, `generic_timer_control`

`include/structo/arch/arm/generic_timer.hpp` drives the Arm Generic Timer, the per-CPU timers and system counter
of every Armv7-A (with the Generic Timer extension) and Armv8-A CPU. It works the same on AArch64 and AArch32,
at EL1, EL2, Secure EL1 and EL3. It has three parts:

- `generic_timer<Regs>`: one timer of the calling CPU as a `hw::timer_ref` backend (one-shot or periodic, by
  interrupt or polled).
- `generic_counter<Regs>`: the physical or virtual count as a `hw::time_source_ref` and `hw::clock_ref` backend.
- `generic_timer_control<Regs>`: what each level controls for the levels below it: the frequency (`CNTFRQ`) and
  Secure EL1's use of the Secure timer (EL3); EL1's use of the physical counter and timer and the virtual offset
  (EL2); and what EL0 may use (EL1).

The register policies choose the timer and the architecture:

- `arch/arm64/generic_timer_regs.hpp` holds the AArch64 policies, using `MRS`/`MSR` from `sysregs_generated.hpp`.
- `arch/arm/generic_timer_regs.hpp` holds the AArch32 policies, using `MRC`/`MCR`/`MRRC`/`MCRR`.

The policies have no state, and the same driver code runs on both architectures.

## The timers

| `generic_timer_kind` | AArch64 policy | AArch32 policy | Compares with | PPI | Used from |
|---|---|---|---|---|---|
| `el1_physical` | `arm64::el1_physical_timer` (`CNTP_*_EL0`) | `arm::el1_physical_timer` (`CNTP_*`) | `CNTPCT` | 30 | EL1 if EL2 allows it, EL2, EL3 |
| `el1_virtual` | `arm64::el1_virtual_timer` (`CNTV_*_EL0`) | `arm::el1_virtual_timer` (`CNTV_*`) | `CNTVCT` (`CNTPCT − CNTVOFF`) | 27 | EL1, EL2, EL3 |
| `el2_physical` | `arm64::el2_physical_timer` (`CNTHP_*_EL2`) | `arm::el2_physical_timer` (`CNTHP_*`, Hyp mode) | `CNTPCT` | 26 | EL2, EL3 |
| `el2_virtual` | `arm64::el2_virtual_timer` (`CNTHV_*_EL2`, FEAT_VHE) | — | `CNTPCT` (virtual offset zero) | 28 | EL2, EL3 |
| `secure_el1_physical` | `arm64::secure_el1_physical_timer` (`CNTPS_*_EL1`) | `arm::secure_physical_timer` (`CNTP_*` in Secure state) | `CNTPCT` | 29 | EL3; Secure EL1 if `SCR_EL3.ST` is set |
| `secure_el2_physical` | `arm64::secure_el2_physical_timer` (`CNTHPS_*_EL2`, FEAT_SEL2) | — | `CNTPCT` | 20 | Secure EL2, EL3 |
| `secure_el2_virtual` | `arm64::secure_el2_virtual_timer` (`CNTHVS_*_EL2`, FEAT_SEL2) | — | `CNTPCT` (virtual offset zero) | 19 | Secure EL2, EL3 |

Notes on the table:

- **PPIs.** The PPIs are the Server Base System Architecture's numbers. `generic_timer_config::ppi` takes the
  devicetree's number when a board differs.
- **The EL2 virtual timers.** They take no `CNTVOFF`: a timer at EL2 has no offset, even when `HCR_EL2.E2H` is
  clear and `CNTVCT_EL0`, as EL2 reads it, has the offset taken off. The policies therefore count from the physical
  count. QEMU confirmed this: with `CNTVOFF` set, a `CNTHV` deadline taken from `CNTVCT` fires at once.
- **AArch32 Secure state.** On AArch32 with EL3 in AArch32, the Secure PL1 modes are EL3, so there is no Secure EL1
  of its own. The Secure physical timer is then `CNTP` in Secure state, banked by `SCR.NS`. A monitor that handles
  its interrupt must clear `SCR.NS` while it does, or it reaches the Non-secure instance.
- **Checking support.** The feature checks are `arm64::has_el2()`, `has_el2_virtual_timer()` and
  `has_secure_el2_timers()`.

`try_init` returns `permission_denied` when the calling level cannot reach the timer:

- an EL2 timer below EL2;
- on AArch32, a timer from User mode, or a Hyp timer outside Hyp and Monitor modes.

Two cases can only be granted by a higher level, and `try_init` cannot see them:

- the EL1 physical timer, when EL2 withholds it;
- `CNTPS`, when `SCR_EL3.ST` is clear.

In those cases the access traps to the higher level, as the QEMU test shows.

## Using it

```cpp
#include <structo/arch/arm/generic_timer.hpp>
#include <structo/arch/arm64/generic_timer_regs.hpp>   // or arch/arm/generic_timer_regs.hpp

namespace arm = structo::arch::arm;
arm::generic_timer<structo::arch::arm64::el1_virtual_timer> vtimer;   // one per CPU

RELOCO_RETURN_IF_ERROR(vtimer.try_init());          // frequency from CNTFRQ, PPI 27, timer disabled
auto src = pic.map_intr(irq_map_data::from_gsi(vtimer.interrupt()));
RELOCO_RETURN_IF_ERROR(pic.setup_intr(*src, vtimer.interrupt_config(),
                                      [](irq_source &) noexcept { (void)vtimer.handle_interrupt(); }));

structo::hw::timer_ref t(vtimer);
(void)t.set_callback(on_tick);
RELOCO_RETURN_IF_ERROR(t.start_periodic(reloco::duration::from_millis(1)));
```

How the driver behaves:

- **Arming.** `start_ticks`, `start_at` and `try_start` first disable the timer. They then write the compare value
  (`CVAL`) and only then enable it, so the old deadline never fires against the new setting.
- **The interrupt.** The timer's output is level-sensitive. It stays asserted while the timer is enabled, unmasked
  and due. `handle_interrupt` deals with it:
  - a periodic timer gets its deadline moved one period on (missed periods are skipped, not replayed);
  - a one-shot timer is disabled;
  - a timer the driver did not arm is disabled too, and `handle_interrupt` returns `false`.
- **Polling.** `set_polled(true)` keeps the interrupt masked (`IMASK`). `timer_ref::wait` (`try_wait`) then sees
  the expiry in `ISTATUS`.

The counters:

```cpp
arm::generic_counter<structo::arch::arm64::virtual_counter> counter;
RELOCO_RETURN_IF_ERROR(counter.try_init());
structo::hw::clock_ref clock(counter);   // or time_source_ref
```

What each level grants the one below:

```cpp
arm::generic_timer_control<structo::arch::arm64::generic_timer_control_regs> control;
control.set_frequency(62'500'000);           // EL3 (CNTFRQ is writable only at the highest level)
control.set_secure_el1_access(true);         // EL3: SCR_EL3.ST
control.set_el1_access({true, false});       // EL2: EL1 reads CNTPCT, no CNTP (the E2H layout is handled)
control.set_virtual_offset(offset);          // EL2: CNTVOFF
control.set_el0_access({true, true, false, true});   // EL1: CNTKCTL
```

When a call comes from too low a level, it returns `permission_denied`. When it is unknown which level is running
(policy `level()` returns 0), the calls are made anyway. The `SCR.ST` calls return `unsupported_operation` on
AArch32, which has no such bit.

## Suspend, resume and CPU hotplug

The timers belong to the CPU and lose their state when it powers down. For a CPU going down:

1. `save` stores the enable and mask bits and the compare value: `context_words()` words, which is 3.
2. `try_disable` stops the timer.

When the CPU comes back, `restore` writes the compare value before the control register. A deadline that passed
while the CPU was down fires at once.

The driver object also keeps the period and the callback, so a periodic timer carries on.

A CPU brought up for the first time calls `try_init` on its own driver.

## Tested on QEMU

[`examples/baremetal_qemu_virt_generic_timer`](../examples/baremetal_qemu_virt_generic_timer/README.md) runs the
drivers on QEMU's virt board with GICv3. It runs on AArch64 and on AArch32, and starts at EL3 and goes down through
every level the board has:

- **AArch64:** EL3 → Secure EL1 → EL3 → EL2 → EL1.
- **AArch32:** Secure SVC → Hyp → Non-secure SVC.

At each level it checks:

- the timers that level owns, by interrupt and polled;
- what it grants the level below, and that an access not yet granted traps;
- save, disable and restore.

It also checks that the Secure timer's FIQ, armed before EL3 leaves, is taken by EL3 while the Non-secure levels
run. `run_matrix.sh` boots nine combinations of architecture, CPU, `secure` and `virtualization`.

## Not covered

- The memory-mapped timers (`CNTBase`/`CNTCTLBase`, the "system timer"): only the CPU's system-register interface
  is covered.
- Event streams (`CNTKCTL.EVNTEN`).
- FEAT_ECV (`CNTPOFF`, the self-synchronized counter views).
- The tick-value registers (`TVAL`), since the driver uses `CVAL` only.
