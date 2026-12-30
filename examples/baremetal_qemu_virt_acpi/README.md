<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_acpi`

A freestanding kernel that reads the machine's ACPI tables with [`structo::acpi`](../../docs/acpi.md), compares them with
the machine that `run.sh` asks QEMU for (4 CPUs and 256 MiB in two NUMA nodes), and looks whether the hardware is where
they say: interrupt controllers, PCI, IOMMU, timers, console.

```
./run.sh            # builds all, and boots them on QEMU at the same time
```

| CPU | Machine |
|---|---|
| AArch64 | GICv3 with ITS, SMMUv3 |
| 32-bit Arm | GICv2 with an MSI frame |
| RV64, above OpenSBI | APLIC and IMSIC, RISC-V IOMMU |
| RV32, above OpenSBI | PLIC |
| x86-64, i386 | q35 with VT-d; the tables are in the BIOS |

The virt boards have no firmware that puts the tables into memory: `fw_cfg.hpp` does that, from the files that QEMU has
for it. The startup files and toolchains are those of `baremetal_qemu_common` and of the neighbours
`baremetal_qemu_virt_gic`, `baremetal_qemu_virt_riscv_irq` and `baremetal_qemu_x86`.
