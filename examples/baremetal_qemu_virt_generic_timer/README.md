<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_generic_timer`

A freestanding test kernel for QEMU's `virt` board that runs structo's Arm Generic Timer drivers
([docs/generic_timer.md](../../docs/generic_timer.md)) at every exception level the board starts above, on AArch64
and AArch32. Interrupts go through the GICv3 driver. Like `baremetal_qemu_virt_gic`, it is a standalone CMake
project with its own toolchain files, not part of the main build.

## Running

Needs `aarch64-linux-gnu-g++`, `arm-linux-gnueabihf-g++`, `qemu-system-aarch64` and `qemu-system-arm`, and a
`reloco` checkout next to `structo` (or `-DRELOCO_INCLUDE_DIR=...`).

```sh
./run_matrix.sh                 # builds both kernels into ./build and boots all nine combinations
```

One combination by hand:

```sh
cmake -S . -B build/aarch64 -DCMAKE_TOOLCHAIN_FILE=toolchain-aarch64.cmake && cmake --build build/aarch64
qemu-system-aarch64 -M virt,gic-version=3,secure=on,virtualization=on -cpu max -nographic -no-reboot \
    -semihosting-config enable=on,target=native -kernel build/aarch64/timer_test.elf
```

The kernel prints each check to the UART. It leaves QEMU through semihosting, with the number of failures as the
exit status.

## What it checks

The kernel starts at whatever level QEMU gives it: EL3 with `secure=on`, EL2 with `virtualization=on` only,
otherwise EL1. It then goes down through the levels below.

**EL3** (AArch32: Secure SVC):
- `CNTFRQ` set and restored.
- The Secure physical timer through `timer_ref`, by its Group 0 FIQ (PPI 29).
- AArch64: the EL1 and EL2 physical timers, polled.
- AArch32: the Hyp timer refused.
- Before leaving, it arms the Secure timer, whose FIQ must reach EL3 while the Non-secure levels run.

**Secure EL1** (AArch64):
- The EL2 timer is refused.
- `CNTPS` traps to EL3 while `SCR_EL3.ST` is clear; an SMC asks EL3 to set it.
- `CNTPS`, `CNTP` and `CNTV`, polled.

**EL2** (AArch32: Hyp mode):
- `CNTVOFF` set.
- EL1 is allowed the physical counter but not the physical timer.
- The EL2 physical timer (PPI 26) and, with FEAT_VHE, the EL2 virtual timer (PPI 28) by interrupt.

**EL1**:
- The EL2 timer and `CNTVOFF` are refused.
- `CNTKCTL` for EL0.
- The virtual count is the physical count minus `CNTVOFF`.
- `CNTP` traps to EL2 until an HVC asks EL2 to allow it.
- The physical (PPI 30) and virtual (PPI 27) timers by interrupt; the virtual timer polled.

Each timer by interrupt gets:
- a one-shot that fires once and not early;
- a 1 ms periodic timer, then `cancel`;
- the CPU going down and back: `save`, `try_disable`, quiet past the deadline, then `restore`, after which the
  timer fires at once.

Each counter is checked as `time_source_ref` and `clock_ref` at `CNTFRQ`.

`run_matrix.sh` boots:
- `secure` × `virtualization` on AArch64 (`-cpu max`, with FEAT_VHE) and AArch32 (`-cpu cortex-a15`);
- AArch64 `-cpu cortex-a53` (no VHE) at EL3 with EL2.

## Files

- `start_aarch64.S`, `start_arm.S`: entry, one vector table per level, and the level changes (`eret` to Secure EL1,
  EL2 and EL1; the AArch32 monitor). The monitor's interrupt entries run with `SCR.NS` clear, so the Secure
  timer's handler reaches the Secure `CNTP`.
- `platform.hpp`: the register policies of the architecture, levels and features, routing, SMC/HVC, decoding traps,
  semihosting.
- `main.cpp`: the checks.
- `runtime.cpp`: UART, panic and faults, global constructors, the C++ runtime pieces, and AArch32's 64-bit division.
