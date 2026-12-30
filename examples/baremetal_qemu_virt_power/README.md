<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_power`

A freestanding kernel that enters the idle states of a CPU through [`structo::power`](../../docs/power.md) and the
driver of its architecture, measures how long it slept, starts and stops the second CPU, and turns the machine off.

```
./run.sh            # builds all, and boots them on QEMU at the same time
```

| CPU | Idle states | Through |
|---|---|---|
| AArch64, 32-bit Arm | WFI, standby | `arch/arm/psci_client.hpp`, and QEMU's PSCI |
| RV64, RV32 | WFI, retentive, and one that loses the registers | `arch/riscv/sbi.hpp`, and OpenSBI |
| x86-64, i386 | HLT; with KVM, those that the host has for MWAIT | `arch/x86/idle.hpp` |

QEMU has no states that save power, no regulators and no P-states: those need a board. The startup files and toolchains
are those of `baremetal_qemu_common` and of the neighbours `baremetal_qemu_virt_gic`, `baremetal_qemu_virt_riscv_irq`
and `baremetal_qemu_x86`.
