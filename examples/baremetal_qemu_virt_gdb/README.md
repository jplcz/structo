<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_gdb`

A freestanding kernel for two CPUs of QEMU's `virt` board that GDB debugs through
[`structo::debug::gdb_stub`](../../docs/gdb_stub.md): AArch64, RV64 and RV32 over the serial port, AArch64 also over UDP
with a virtio network device. QEMU's own GDB server is not involved.

```
./run.sh            # builds all, boots them on QEMU and runs test.py in gdb-multiarch on each
```

`crash_test.elf` is about [crash dumps](../../docs/crash_dump.md): it crashes, resets, finds its dump, and prints it.
`run.sh` makes a core file of that, which `crash_test.py` looks at with GDB.

It takes the aarch64-linux-gnu and riscv64-linux-gnu compilers, QEMU, and a `gdb-multiarch` with Python.

| File | |
|---|---|
| `start_*.S` | Exception entries that save all registers, and the copy loop that survives bad addresses. |
| `board_*.hpp` | Serial port, interrupts between CPUs, debug registers, instruction caches. |
| `main.cpp` | The stub's target, the trap handler, and a program to look at. |
| `test.py` | What GDB does, and the checks. |
| `crash.cpp`, `crash_test.py` | The same for crash dumps. |

To debug it by hand:

```
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a53 -smp 2 -m 128 -display none -monitor none \
    -chardev socket,id=gdb,path=gdb.sock,server=on,wait=off -serial chardev:gdb -kernel build/aarch64/gdb_test.elf
gdb-multiarch -ex 'target remote gdb.sock' build/aarch64/gdb_test.elf
```
