<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_ab_boot`

A boot loader with [A/B slots and rollback protection](../../docs/ab_boot.md), and three versions of a program, on
QEMU's `virt` boards (AArch64, 32-bit Arm, RV64, RV32) and its PC (x86-64, i386). The flash is QEMU's parallel NOR, driven
by `hw/cfi_flash.hpp`.

```
./run.sh            # builds all, boots them on QEMU
```

What happens, in eight starts:

1. Version 1 starts from slot 0, as the factory left it, and confirms itself.
2. It refuses a forged header and a changed program, then installs version 2.
3. Version 2 does not work. After three trials, version 1 is back, and skips version 2.
4. Version 1 installs version 3, which has a higher epoch. It confirms itself, and the counter goes up.
5. Version 3 destroys itself. Version 1 is still there, but the boot loader refuses it.

| File | |
|---|---|
| `loader.cpp` | The boot loader. |
| `program.cpp`, `program.ld` | The three programs. |
| `make_flash.cpp` | Runs on the host: signs the programs and makes the flash image. |
| `layout.hpp` | What is where in the flash, and the keys. |

**This is a test, not a template for a secure device:** the signing key is in the source, reloco's own signature code is
not meant for security, and the "fuses" are a sector of the same flash.

It takes the aarch64-linux-gnu, arm-linux-gnueabihf, riscv64-linux-gnu, x86_64-linux-gnu and i686-linux-gnu compilers, a
C++17 compiler for the host, QEMU, and SeaBIOS (`SEABIOS=` its 256 KiB image, if it is not in `/usr/share/seabios`).
