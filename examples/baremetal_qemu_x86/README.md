<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_x86`

Startup files that freestanding x86 test kernels share, for i386 and x86-64: QEMU starts them with `-kernel` as PVH
guests. There is no kernel in this directory; [`baremetal_qemu_virt_gdb`](../baremetal_qemu_virt_gdb/README.md) has two.

| File | |
|---|---|
| `start.S` | Entry, page tables, the second CPU, and exception entries that save all registers. |
| `platform.hpp` | Serial port, exception vectors, local APIC, reset, and leaving QEMU. |
| `runtime.*`, `linker.ld`, `toolchain-*.cmake` | As in `baremetal_qemu_virt_gic`. |
