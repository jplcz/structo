<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Arm GIC drivers: `gicv2`, `gicv3`

| Header | What |
|---|---|
| `include/structo/arch/arm/gic_regs.hpp` | Register maps: `gic::gicd::` (distributor), `gic::gicc::` (GICv2 CPU interface), `gic::gicr::` (GICv3 redistributor), `gic::icc::` (GICv3 system registers) |
| `include/structo/arch/arm/gic_common.hpp` | `gic::world`, `gic::config`, the groups as `irq_security_domain` values, `gic::decode_fdt`, `gic::native_sync` |
| `include/structo/arch/arm/gicv2.hpp` | `gicv2<MaxIntids, Sync>`: GICv2 (and GICv1 with the Security Extensions) |
| `include/structo/arch/arm/gicv3.hpp` | `gicv3<CpuInterface, MaxIntids, MaxCpus, Sync>`: GICv3/GICv4 with affinity routing |
| `include/structo/arch/arm64/gicv3_cpu_interface.hpp` | `arm64::gicv3_cpu_interface`: `ICC_*_EL1/EL2/EL3` through `MRS`/`MSR` |
| `include/structo/arch/arm/gicv3_cpu_interface.hpp` | `arm::gicv3_cpu_interface`: `ICC_*` through CP15 on AArch32 |

Both drivers are adapted to [`hw::irqc_ref`](irqc_ref.md): `map_intr` takes a devicetree specifier or a flat INTID
(`irq_map_data::from_gsi`), `setup_intr` sets the trigger, claims the interrupt for the driver's world (group and
priority), routes an SPI to the calling CPU and enables it, and `send_ipi` sends SGIs. The drivers also have their
own per-INTID calls (`set_enabled`, `set_pending`, `set_priority`, `set_trigger`, `set_group`, `set_target`,
`send_sgi`), for code that needs no `irqc_ref`.

The GICv2 distributor and CPU interface are memory-mapped, so `gicv2` is the same on AArch32 and AArch64. The GICv3
CPU interface is system registers, reached through a `CpuInterface` policy: `arm64::gicv3_cpu_interface`,
`arm::gicv3_cpu_interface`, or a model in host tests (see `tests/test_gic.cpp`).

## Worlds

A driver is told which Security state its code runs in (`gic::config::security`) and reads from `GICD_TYPER` whether
the GIC has two Security states.

| | GIC with two Security states | GIC with one (`GICv2` without Security Extensions, `GICD_CTLR.DS`) |
|---|---|---|
| **Secure world** (TrustZone firmware, a TEE) | Owns the grouping. Distributor initialization puts every interrupt in Non-secure Group 1; `setup_intr` claims a source for the Secure world: Group 0 on GICv2 and at EL3, Secure Group 1 at Secure EL1 on GICv3. `assign_security_domain` hands a source to any group. GICv2 Group 0 is signalled as FIQ. | Both groups: sources go to Group 0 (GICv2, IRQ unless `config::group0` says FIQ) or Group 1 (GICv3), as Linux does. |
| **Non-secure world** (the REE) | Non-secure Group 1 only. Asking for another group, or an SGI of another group, fails with `error::permission_denied`. | As above. |

The groups are `irq_security_domain` values: `gic::group0` (0), `gic::group1_non_secure` (1), `gic::group1_secure`
(2, GICv3 only).

## Using it

```cpp
namespace arm = structo::arch::arm;

// QEMU virt, GICv3: GICD at 0x0800'0000, redistributors at 0x080A'0000.
structo::mmio_space_backend window(reinterpret_cast<void *>(0x0800'0000), 0x100'0000);
structo::io_space_ref<structo::device_io_space> regs(window);
static arm::gicv3<structo::arch::arm64::gicv3_cpu_interface, 288> gic(regs, 0x0, 0xA'0000);

arm::gic::config cfg;
cfg.security = arm::gic::world::non_secure;
(void)gic.try_init(cfg);           // boot CPU: distributor, its redistributor, its CPU interface

structo::hw::irqc_ref pic(gic);
auto uart = pic.map_intr(structo::hw::irq_map_data::from_gsi(33));
(void)pic.setup_intr(*uart, {structo::hw::irq_trigger::level, structo::hw::irq_polarity::active_high}, on_uart);

// In the IRQ and FIQ exception vectors:
(void)gic.dispatch();              // acknowledge, call the handler, end; until nothing is pending
```

Secondary CPUs call `try_init_cpu(index)` after the boot CPU's `try_init`. SGIs and PPIs (INTIDs 0..31) are per CPU:
enabling or configuring one acts on the calling CPU's copy. Interrupts end with `EOImode` 0, after the handler, so a
level-triggered device must be quieted by its handler.

A Secure-world driver at EL3 that hands the CPU to the Non-secure world keeps working underneath it: its Group 0
interrupts arrive as FIQs at EL3 (or Monitor mode), where its `dispatch()` takes them.

## Tested on QEMU

`examples/baremetal_qemu_virt_gic` is a freestanding kernel that runs both drivers on QEMU's virt board, AArch64
and AArch32, GICv2 and GICv3, with and without `secure=on`. With Security it runs the checks in the Secure world,
hands the interrupts over, drops to the Non-secure world and runs them again through a Non-secure driver, while a
Secure timer interrupt is taken by the Secure driver underneath. `run_matrix.sh` builds and boots all eight
combinations.

## Not covered

LPIs and the ITS, the extended SPI/PPI ranges, several GICv3 redistributor regions, the GICv3 memory-mapped (legacy)
CPU interface, the virtualization interfaces (`GICH`/`GICV`, `ICH_*`), and split priority drop/deactivation
(`EOImode` 1).
