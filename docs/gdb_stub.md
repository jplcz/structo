<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Debugging a kernel with GDB

`structo::debug::gdb_stub` ([`debug/gdb_stub.hpp`](../include/structo/debug/gdb_stub.hpp)) lets GDB debug the kernel it
is built into, over a serial port or the network. It needs no emulator and no debug probe, allocates nothing, and takes
no interrupts. C++17.

GDB can then

- read and write registers and memory, with addresses that do not exist reported as such,
- set breakpoints, watchpoints and breakpoints in debug registers, and step,
- stop the kernel with Ctrl-C, detach and connect again,
- see every CPU as a thread: all stop together, and while one steps the others stand still,
- show the kernel's messages (`console`) and run its commands (`monitor ...`).

| | Registers | Steps | Debug registers |
|---|---|---|---|
| `gdb_arm64` | x0–x30, sp, pc, cpsr | by the CPU | `arch/arm64/debug_regs.hpp` |
| `gdb_riscv<Word>` | x0–x31, pc | breakpoints where the next instruction can be | no |
| `gdb_arm` | r0–r12, sp, lr, pc, cpsr | with breakpoints, A32 and Thumb | `arch/arm/debug_regs.hpp` |
| `gdb_x86_64`, `gdb_i386` | general, flags, segments | by the CPU | `arch/x86/debug_regs.hpp` |

There are no floating-point or vector registers.

## What the kernel provides

1. **A target**: bytes to and from GDB, memory access that survives a fault, and what else it can do. The header lists
   every function; only four are required.
2. **Exception entries that save all registers** as one of the frames in
   [`debug/cpu_frame.hpp`](../include/structo/debug/cpu_frame.hpp), and restore them from it.
3. **Three calls**, all with interrupts masked:
   - `enter(cpu, frame, reason)` for exceptions a debugger wants to see. `decode` of the architecture tells which.
   - `park(cpu, frame)` when `Target::stop_cpus` has interrupted this CPU.
   - `poll()` when bytes arrive; if it returns true, `enter`.

[`examples/baremetal_qemu_virt_gdb`](../examples/baremetal_qemu_virt_gdb/README.md) is all of this for
AArch64, 32-bit Arm, RISC-V and x86, in a few hundred lines each. `examples/gdb_stub_linux_demo.cpp` does it for x86-64 in a Linux process.

Memory access that survives a fault is a copy loop at known addresses: the exception handler sends a fault inside it to
its failure exit. After writing, make instruction fetches see it (`dc cvau`/`ic ivau`, `fence.i` on every hart), and if
code is mapped read-only, write through another mapping.

## Connecting

```
gdb-multiarch kernel.elf
(gdb) target remote /dev/ttyUSB0            # after: set serial baud 115200
(gdb) target remote udp:10.0.0.2:3333
```

The kernel waits for GDB at the first breakpoint compiled into it or the first fault; or connect while it runs.

**Over the network**, [`debug/gdb_udp_port.hpp`](../include/structo/debug/gdb_udp_port.hpp) (C++20) works any driver made
for `hw::ethernet_nic` by polling, with its own ARP, IPv4 and UDP, so it works while the kernel's network stack stands
still. Whoever can reach the port controls the machine: use it on development networks only.

## Good to know

- `step` and `next` over code that waits for another CPU (a held lock) do not get anywhere, as that CPU stands still. Set
  a breakpoint behind it and `continue`.
- For RISC-V, GDB steps by itself: it sets breakpoints and lets all CPUs run to them. `set scheduler-locking step` holds
  the others. It cannot step through every `lr`/`sc` loop, and assumes watchpoints in hardware: say
  `set can-use-hw-watchpoints 0`.
- For 32-bit Arm the same holds, unless GDB is told `set osabi GNU/Linux` before it connects: then the stub steps, with
  the other CPUs held.
- Many ARMv7 chips keep the debug registers for an external debugger; `debug_registers::begin` says so.
- The stub cannot debug itself. Set no breakpoints in its code, the target's, or the exception entries, and do not step
  into `poll()` or `console()`: the stub would wait for a lock that the stopped code holds.
- Changes to `sp` only work if the exception exit restores it.
- LLDB connects as well (`gdb-remote`).
