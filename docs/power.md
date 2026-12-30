<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Power management

`structo::power` decides how fast a CPU runs, how deep it sleeps and what happens when it gets hot. It has no thread,
timer or lock of its own: the scheduler, the idle loop and a periodic timer call it, and a small driver does what it
decided.

| Header | |
|---|---|
| `power/cpu_frequency.hpp` | `busy_tracker`: how busy a CPU is. `cpu_frequency`: the operating point of a clock domain. `voltage_scaled_clock`: a clock and a regulator, in the right order. |
| `power/cpu_idle.hpp` | `idle_governor`: which idle state is worth it. |
| `power/thermal.hpp` | `thermal_zone`: cooling by degrees, warnings, and when to turn off. |
| `power/fdt_power.hpp` | Operating points, idle states and thermal zones from a device tree. |
| `arch/arm/psci_client.hpp` | PSCI: idle states, CPUs on and off, suspend, reset, power off; 32-bit and 64-bit Arm. |
| `arch/riscv/sbi.hpp` | The same through SBI (HSM, SUSP, SRST), and CPPC for the speed; RV32 and RV64. |
| `arch/x86/idle.hpp` | MWAIT and its states; i386 and x86-64. |
| `arch/x86/pstate.hpp` | Speeds: `intel_hwp`, `intel_pstate`, `amd_pstate`. |

## Speed

Each CPU has a `busy_tracker`, which is told when the CPU goes idle and when it is back. Its utilization does not depend
on the speed the CPU had meanwhile, if it is told that too (`set_speed`). `cpu_frequency::update` takes the utilization
of the busiest CPU of the domain, adds 25%, and goes to the slowest point that is enough: up soon, down only after less
was enough for 20 ms (`cpu_frequency_options`).

`limit` caps the speed from any CPU, for cooling; `require` keeps it up, for a deadline. The driver is anything with
`result<void> set(const operating_point &) const noexcept`.

## Idle

`idle_governor::select` gets the time until the next timer expires and the latency that is acceptable, and returns the
number of a state; `record` tells it how long the sleep was. If other interrupts usually come first, it stays in a state
that pays off by then.

A state with `stops_timer` needs another timer to wake the CPU up. After one with `loses_context` the CPU goes on at the
entry point that was given to the firmware, with the MMU off: save its registers first.
[`examples/baremetal_qemu_virt_power`](../examples/baremetal_qemu_virt_power/README.md) shows both for each architecture.

## Heat

`thermal_zone::update` takes a temperature. Above a passive trip the cooling level rises by one per call while the
temperature does not fall, and falls again below the trip and its hysteresis. 10 °C above a trip there is all the
cooling at once. `critical` stays set: turn the machine off.

```cpp
const auto state = zone.update(sensor_millicelsius());
domain.limit(domain.points().size() - 1 - state.level);
```

## What is not here

- SCMI, through which some Arm systems set clocks: write a driver with `set` for it.
- The idle states and P-states of ACPI (`_CST`, `_PSS`), which are AML programs.
- Energy-aware scheduling: `operating_point::milliwatts` is there for a scheduler that wants it.
- The P-state drivers were tested against a model of the registers only: QEMU does not have them.
