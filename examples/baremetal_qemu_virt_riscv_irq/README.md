<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_riscv_irq`

A freestanding test kernel for QEMU's `virt` board. It runs structo's RISC-V interrupt controller drivers
([docs/riscv_irq.md](../../docs/riscv_irq.md)) on RV64 and RV32, at machine level and then at supervisor level,
with each controller the board can have. It is the RISC-V counterpart of
[`baremetal_qemu_virt_gic`](../baremetal_qemu_virt_gic/README.md).

| `-M virt,aia=` | Controller | Machine level | Supervisor level |
|---|---|---|---|
| `none` | PLIC | the M-mode context of hart 0 | the S-mode context |
| `aplic` | APLIC, direct delivery | the root domain (`0x0c00'0000`) | the child domain (`0x0d00'0000`), with the sources the root delegates |
| `aplic-imsic` | APLIC, MSI delivery, and IMSICs | the root domain into the M-level interrupt file (`0x2400'0000`) | the child domain into the S-level file (`0x2800'0000`) |

Each controller runs with `aclint=off`, where the core-local interruptor is a SiFive CLINT, and with `aclint=on`,
where it is the ACLINT's separate MTIMER, MSWI and SSWI devices (with the IMSICs, which carry the IPIs, only the
MTIMER). The kernel finds them in the devicetree QEMU passes in `a1`.

## Building and running

It needs a RISC-V cross compiler (`g++-riscv64-linux-gnu`, which targets RV32 too) and `qemu-system-riscv64`,
`qemu-system-riscv32`. It uses the AIA CPU extensions (`smaia`, `ssaia`) from QEMU 8.

```sh
./run_matrix.sh                     # both architectures, all three controllers, CLINT and ACLINT

cmake -S . -B build/riscv64 -DCMAKE_TOOLCHAIN_FILE=toolchain-riscv64.cmake && cmake --build build/riscv64
qemu-system-riscv64 -M virt,aia=aplic-imsic -cpu rv64,smaia=true,ssaia=true -nographic -bios none \
    -kernel build/riscv64/riscv_irq_test.elf
```

The kernel prints each check to the UART. It leaves QEMU through the virt board's test device, with the number of
failures as the exit status.

## What it checks

The kernel detects the controller from the hardware: an APLIC's `domaincfg` reads `0x80` in its top byte, and its
probe tells direct from MSI delivery. Each level, through `hw::irqc_ref` where there is a call for it:

- **Probing:** the line storage of each driver is sized from what its `probe()` reports.
- **Wired interrupts:**
  - the 16550's transmit interrupt (source 10), a real level-triggered line;
  - at machine level, the Goldfish RTC's alarm (source 11).
- **Software-pended interrupts**, delivered, masked (they stay quiet) and unmasked (delivered):
  - APLIC source 20, with nothing wired to it;
  - IMSIC identity 201.
  - The PLIC refuses `set_pending`.
- **IMSIC IPI:** to the hart itself, through its interrupt file.
- **Handing an interrupt to a thread:**
  - **PLIC:** the 16550's interrupt stays claimed. A new request from the device is not forwarded until
    `post_ithread` completes it.
  - **APLIC, IMSIC:** the interrupt stays masked and does not fire again until `post_ithread`.
- **Suspend and hart hotplug:** the controller and hart contexts are saved, scrambled as power loss would, restored,
  and the interrupts are delivered again. The IMSIC's pending bits are kept.
- **Strays:** no interrupt arrives without a handler.

At machine level, the core-local devices (`aclint.hpp`, `clint.hpp`):

- **`mtime`:** through `time_source_ref` and `clock_ref`, agreeing with the `time` CSR, at the devicetree's timebase.
- **The machine timer, through `timer_ref`:**
  - a one-shot timer interrupts and calls back once;
  - a periodic one ticks every millisecond until cancelled;
  - `remaining()` counts down;
  - with `mie.MTIE` masked, `wait()` polls the expiry;
  - a hart going offline keeps its timer quiet, and a deadline that passed meanwhile fires on its return;
  - across a suspend that resets `mtime` and the compares, `mtime` is restored without running backwards and the
    armed timer still fires once.
- **MSWI IPIs, through `irqc_ref`** (and, at supervisor level, the SSWI's):
  - an IPI to itself;
  - three identities sent while masked arrive on one software interrupt, each handler once;
  - a masked identity stays pending and is raised again when unmasked;
  - a deferred identity stays masked until `post_ithread`;
  - an IPI sent while the hart was offline is taken when it comes back.

Machine level then keeps the RTC and arms it. On the APLIC it also delegates sources 10 and 20 to the child domain;
the delegation reads back, and the root's own calls on those sources are refused. It drops to S-mode through
`mret`, with:
- a PMP entry over all memory;
- `mcounteren`;
- the supervisor external and software interrupts delegated.

The supervisor phase runs the same checks through its own drivers. It also checks that the RTC's interrupt was taken
by M-mode underneath it.

## Files

| File | Role |
|---|---|
| `start.S` | Entry (keeping the devicetree pointer), the machine and supervisor trap vectors, the drop to S-mode |
| `platform.hpp` | Interrupt masking per level (external, timer, software), the time counter, the 16550, the Goldfish RTC, the exit device |
| `main.cpp` | Devicetree discovery and the checks |
| `runtime.cpp`, `runtime.hpp` | UART output, global constructors, the `RELOCO_KERNEL_PANIC` hook, 64-bit division for RV32 |
| `linker.ld` | The image at `0x8000'0000`, with the stacks |
| `compat/gnu/` | Empty glibc stub lists for the soft-float ABIs: the toolchain ships glibc headers for `lp64d` only |
