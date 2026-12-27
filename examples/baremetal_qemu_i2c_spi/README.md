<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_i2c_spi`

A freestanding kernel that tests the [I2C and SPI drivers](../../docs/i2c_spi.md) on the QEMU boards that have such
controllers:

| Board | CPU | Controller | Device |
|---|---|---|---|
| `xilinx-zynq-a9` | 32-bit Arm | Cadence SPI | 16 MiB flash without SFDP |
| `xlnx-zcu102` | AArch64 | Cadence SPI | 1 MiB flash without SFDP |
| `sifive_u` | RV64, RV32 | SiFive SPI | 32 MiB flash with SFDP and 4-byte addresses |
| `sabrelite` | 32-bit Arm | i.MX I2C | 32 KiB EEPROM |
| `imx8mp-evk` | AArch64 | i.MX I2C | 32 KiB EEPROM |
| `vexpress-a9` | 32-bit Arm | I2C on two pins | 32 KiB EEPROM |
| `q35` | x86-64, i386 | ICH SMBus | 256-byte EEPROM of a memory module |

```
./run.sh            # builds all, boots them on QEMU
```

`run.sh` puts a text into the image of each chip, which the kernel must find, and looks for the one that the kernel
writes. The EEPROMs of the `q35` have no image, so there the kernel only reads its own text back. QEMU has no x86 board
with SPI, and no RISC-V board with I2C.

It takes the aarch64-linux-gnu, arm-linux-gnueabihf, riscv64-linux-gnu, x86_64-linux-gnu and i686-linux-gnu compilers and
QEMU 11 or newer.
