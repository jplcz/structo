<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_iommu`

A freestanding kernel that tests the [IOMMU drivers](../../docs/iommu.md) on QEMU: SMMUv3 on AArch64 and 32-bit Arm, the
RISC-V IOMMU on RV64 and RV32, VT-d on x86-64 and i386.

```
./run.sh            # builds all, boots them on QEMU
```

Two of QEMU's `edu` devices copy memory by DMA and send MSIs. The kernel checks what arrives and which faults are
reported: translation in each stage, read-only and unmapped pages, large pages, devices without a domain, `bypass()`,
MSIs, interrupt remapping (x86), and the configuration space of `passthrough_function`.

It takes the aarch64-linux-gnu, arm-linux-gnueabihf, riscv64-linux-gnu, x86_64-linux-gnu and i686-linux-gnu compilers and
QEMU 10 or newer.

What QEMU does differently from hardware:

- QEMU 11.0 refuses RISC-V page tables whose non-leaf entries have a clear U bit, as the specification wants them.
  `for_qemu` in `main.cpp` sets it. Later versions do not need that.
- Its VT-d lets interrupts in the old format through when remapping is on, so the test does not check that they are
  refused.
