<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_sdhci`

A freestanding kernel that tests the [SD card and eMMC driver](../../docs/mmc.md) on QEMU, on AArch64, 32-bit Arm, RV64,
RV32, x86-64 and i386.

```
./run.sh            # builds all, boots them on QEMU
```

Three `sdhci-pci` controllers have an SD card of 64 MiB, one of 4 GiB, and an eMMC. The kernel tests each with DMA and
without: it reads what `run.sh` has put into the images and writes what `run.sh` looks for afterwards, also in the
eMMC's boot partitions. In the RPMB it programs a key, keeps a rollback counter and [files](../../docs/rpmb_files.md), and
tries a wrong key.

It takes the aarch64-linux-gnu, arm-linux-gnueabihf, riscv64-linux-gnu, x86_64-linux-gnu and i686-linux-gnu compilers and
QEMU 11 or newer, whose eMMC has an RPMB. The images are sparse files of up to 4 GiB.
