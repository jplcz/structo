<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_gic`

A freestanding test kernel for QEMU's `virt` board that runs structo's GIC drivers ([docs/gic.md](../../docs/gic.md))
on QEMU's GICv2 and GICv3 models, on AArch64 and AArch32, in the Secure and the Non-secure world. Like
`baremetal_x86`, it is a standalone CMake project with its own toolchain files, not part of the main build.

## Running

Needs `aarch64-linux-gnu-g++`, `arm-linux-gnueabihf-g++`, `qemu-system-aarch64` and `qemu-system-arm`, and a
`reloco` checkout next to `structo` (or `-DRELOCO_INCLUDE_DIR=...`).

```sh
./run_matrix.sh                 # builds both kernels into ./build and boots all eight combinations
```

One combination by hand:

```sh
cmake -S . -B build/aarch64 -DCMAKE_TOOLCHAIN_FILE=toolchain-aarch64.cmake && cmake --build build/aarch64
qemu-system-aarch64 -M virt,gic-version=3,secure=on -cpu cortex-a53 -nographic -no-reboot \
    -semihosting-config enable=on,target=native -kernel build/aarch64/gic_test.elf
```

The kernel prints each check to the UART and leaves QEMU through semihosting with the number of failures as the
exit status.

## What it checks

The kernel finds the GIC version from the distributor's `PIDR2` and the world it booted in (EL3, or AArch32
`ID_PFR1.Security`). Each phase, through `hw::irqc_ref` where there is a call for it:

- an SGI to the CPU itself, and one through `irqc_ref::send_ipi`;
- the virtual timer (PPI 27);
- the PL011's transmit interrupt (SPI 33), a real level-triggered SPI;
- a software-pended edge SPI (40), masked (stays quiet) and unmasked (delivered);
- Secure world: an SPI handed to Non-secure Group 1 no longer reaches it, and reads back as Non-secure Group 1;
- Non-secure world: moving an interrupt to Group 0 fails with `permission_denied`;
- no interrupt arrives without a handler;
- split priority drop/deactivation (`config::split_eoi`): an SPI taken twice proves `DIR` deactivates it;
- a handler that calls `defer_to_thread()`, in both EOI modes: the interrupt stays masked (EOImode 0) or active
  (split EOI) and does not fire again until `irqc_ref::post_ithread` completes it;
- a system suspend and the CPU going offline: distributor and CPU contexts saved into storage sized from the
  driver's `*_context_words()`, the redistributor put to sleep (GICv3, where the world may; the Non-secure world of a
  GIC with two Security states gets `permission_denied`), the state scrambled, restored, and the SPI and the timer
  delivered again with their priorities and triggers back;
- GICv3, Non-secure world: LPIs enabled, the ITS set up, a device's events mapped to LPIs 8192 and 8193 and raised
  by an `INT` command and by a write to `GITS_TRANSLATER`, an LPI masked through the configuration table (`INVALL`)
  and unmasked, and an ITS context saved and restored.

Each driver's line storage is carved from a pool to the size its `probe()` reports.

With `secure=on` there are two phases. The Secure one runs at EL3 (AArch64) or in Secure SVC (AArch32, where EL3 is
AArch32). It then hands the test interrupts to Non-secure Group 1 and arms the Secure physical timer (PPI 29) as a
Group 0 interrupt. Then it drops to Non-secure EL1 / SVC (AArch32 through an SMC to its monitor). The Non-secure
phase runs the same checks through its own driver, and checks that the Secure timer's FIQ was taken by EL3 / Monitor
mode underneath it.

## Files

| File | Role |
|---|---|
| `start_aarch64.S`, `start_arm.S` | Entry, stacks, vectors (one table for VBAR_EL3 and VBAR_EL1; VBAR and MVBAR on AArch32), the drop to the Non-secure world |
| `platform.hpp` | The CPU-specific helpers: Security state, interrupt masking, the timers, semihosting exit |
| `main.cpp` | The checks |
| `runtime.cpp`, `runtime.hpp` | UART output, global constructors, the `RELOCO_KERNEL_PANIC` hook, fault reporting |
| `linker.ld` | The image at `0x4010'0000` in QEMU's RAM, with the stacks |

The `memcpy`/`memset`/... routines come from `../baremetal_x86/thirdparty/freebsd_libc`. The MMU stays off, so the
kernels are built for strict alignment. AArch32 uses the hard-float ABI of its toolchain: VFP is enabled in both
worlds, and the interrupt entries save the caller-saved VFP registers.
