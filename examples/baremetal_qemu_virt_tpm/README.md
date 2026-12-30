<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_tpm`

A freestanding kernel that uses the machine's TPM 2.0 through [`structo::tpm`](../../docs/tpm.md): it measures itself,
compares the log with the PCR, seals a key and opens it, sees that it stays closed after another measurement, and counts
its boots in the TPM.

```
./run.sh            # builds all, and boots each twice on QEMU, at the same time
```

It needs `swtpm`, whose TPM QEMU gives to the kernel.

| CPU | Interface | Where |
|---|---|---|
| AArch64, 32-bit Arm | FIFO | `0x0C00'0000`, the first device of the virt board's platform bus |
| RV64, RV32, above OpenSBI | FIFO | `0x0400'0000`, the same |
| x86-64, i386 | FIFO and CRB | `0xFED4'0000` |

The startup files and toolchains are those of `baremetal_qemu_common` and of the neighbours `baremetal_qemu_virt_gic`,
`baremetal_qemu_virt_riscv_irq` and `baremetal_qemu_x86`.
