<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Arm GIC drivers: `gicv2`, `gicv3`, `gicv3_its`, `gicv2_hyp`, `gicv3_hyp`

| Header | What |
|---|---|
| `include/structo/arch/arm/gic_regs.hpp` | Register maps: `gic::gicd::` (distributor, both SPI ranges), `gic::gicc::` (GICv2 CPU interface), `gic::gicr::` (GICv3 redistributor, LPIs), `gic::gits::` (ITS registers and commands), `gic::icc::` (GICv3 system registers), `gic::gich::`/`gic::ich::`/`gic::vgic::` (virtualization) |
| `include/structo/arch/arm/gic_common.hpp` | `gic::world`, `gic::config`, `gic::line`, `gic::dma_buffer`, the groups as `irq_security_domain` values, `gic::decode_fdt`, `gic::native_sync` |
| `include/structo/arch/arm/gicv2.hpp` | `gicv2<Sync>`: GICv2 (and GICv1 with the Security Extensions) |
| `include/structo/arch/arm/gicv3.hpp` | `gicv3<CpuInterface, Sync>`: GICv3/GICv4 with affinity routing, extended INTID ranges, redistributor regions, LPIs |
| `include/structo/arch/arm/gicv3_its.hpp` | `gicv3_its<Gic, Sync>`: the GICv3 Interrupt Translation Service (MSIs to LPIs) |
| `include/structo/arch/arm/gic_virt.hpp` | `gic::virtual_interrupt`, `gic::vcpu_state`, `gic::hyp_info`, `gic::maintenance_status`: what both hypervisor drivers share |
| `include/structo/arch/arm/gicv2_hyp.hpp` | `gicv2_hyp<Sync>`: the GICv2 virtual interface control (`GICH`) |
| `include/structo/arch/arm/gicv3_hyp.hpp` | `gicv3_hyp<HypInterface, Sync>`: the GICv3 virtual interface control (`ICH_*_EL2`) |
| `include/structo/arch/arm64/gicv3_cpu_interface.hpp`, `include/structo/arch/arm/gicv3_cpu_interface.hpp` | `gicv3_cpu_interface`: `ICC_*` through `MRS`/`MSR` (AArch64) or CP15 (AArch32) |
| `include/structo/arch/arm64/gicv3_hyp_interface.hpp`, `include/structo/arch/arm/gicv3_hyp_interface.hpp` | `gicv3_hyp_interface`: `ICH_*` the same way, as `gicv3_hyp`'s policy |

`gicv2` and `gicv3` are adapted to [`hw::irqc_ref`](irqc_ref.md): `map_intr` takes a devicetree specifier (all four
types: SPI, PPI, extended SPI, extended PPI), a flat INTID (`irq_map_data::from_gsi`) or, on `gicv3` with LPIs, an
MSI vector (`irq_map_data::from_msi`, vector `n` is LPI `8192 + n`). `setup_intr` sets the trigger, claims the
interrupt for the driver's world (group and priority), routes an SPI to the calling CPU and enables it; `send_ipi`
sends SGIs. The drivers also have their own per-INTID calls (`set_enabled`, `set_pending`, `set_active`,
`set_priority`, `set_trigger`, `set_group`, `set_target`, `send_sgi`, and getters), for code that needs no `irqc_ref`.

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
(2, GICv3 only). LPIs are always Non-secure Group 1.

## Storage comes from the caller, sized from the hardware

The drivers have no capacity template parameters. `probe()` reads what the GIC has (`gicv2_info`, `gicv3_info`:
lines, extended PPIs and SPIs, redistributors, LPI ID bits, ...) and the caller hands `try_init` storage of that size:
one `gic::line` per INTID slot (`gicv2_info::lines`, `gicv3_info::line_slots()`), and on GICv3 one `gicv3_cpu` per
CPU. LPIs, the ITS and the suspend contexts take caller memory the same way, sized by static helpers
(`gicv3::property_table_bytes`, `pending_table_bytes`, `gicv3_its::itt_bytes`, `*_context_words()`).

## Using it

```cpp
namespace arm = structo::arch::arm;
using gic_t = arm::gicv3<structo::arch::arm64::gicv3_cpu_interface>;

// QEMU virt, GICv3: GICD at 0x0800'0000, redistributors at 0x080A'0000.
structo::mmio_space_backend window(reinterpret_cast<void *>(0x0800'0000), 0x100'0000);
structo::io_space_ref<structo::device_io_space> regs(window);
static gic_t gic(regs, 0x0, 0xA'0000);   // or: (regs, gicd, span<const gic::redistributor_region>)

static arm::gic::line lines[1024 + 64 + 1024];
static arm::gicv3_cpu cpus[8];
auto info = gic.probe();                  // info->line_slots() lines are needed

arm::gic::config cfg;
cfg.security = arm::gic::world::non_secure;
(void)gic.try_init(cfg, {reloco::span(lines).first(info->line_slots()), reloco::span(cpus)});

structo::hw::irqc_ref pic(gic);
auto uart = pic.map_intr(structo::hw::irq_map_data::from_gsi(33));
(void)pic.setup_intr(*uart, {structo::hw::irq_trigger::level, structo::hw::irq_polarity::active_high}, on_uart);

// In the IRQ and FIQ exception vectors:
(void)gic.dispatch();                     // acknowledge, call the handler, end; until nothing is pending
```

Secondary CPUs call `try_init_cpu(index)` after the boot CPU's `try_init`. SGIs, PPIs and extended PPIs are per CPU:
enabling or configuring one acts on the calling CPU's copy. `config::init_distributor` and `config::init_private`
leave the distributor or the private interrupts as found (a guest, or a world that is not the GIC's owner).

A Secure-world driver at EL3 that hands the CPU to the Non-secure world keeps working underneath it: its Group 0
interrupts arrive as FIQs at EL3 (or Monitor mode), where its `dispatch()` takes them.

## Ending interrupts, and handing them to a thread

With `EOImode` 0 (the default) `dispatch` ends an interrupt after its handler with one write: priority drop and
deactivation. With `config::split_eoi` the two are separate: `dispatch` drops the priority (`EOIR`) and then
deactivates (`GICC_DIR`/`ICC_DIR`), and `deactivate(ack)` is there for a caller's own loop.

A handler that leaves the work to a thread calls `defer_to_thread()`. `dispatch` then ends the interrupt without
letting it fire again before the thread is done: with `EOImode` 0 it masks it; with split EOI it leaves it active
(no masking, the interrupt simply cannot be taken). The thread finishes with `complete_deferred(intid, unmask)`,
which `irqc_ref::post_ithread` calls (unmasking only if the source is still enabled); `pre_ithread` masks it for an
interrupt-thread loop of the caller's own. `defer_deactivation()` (split EOI only) leaves just the deactivation to
later, for a hardware interrupt forwarded to a guest. LPIs have no active state: they are only masked.

## LPIs and the ITS (GICv3)

```cpp
alignas(4096) static uint8_t props[gic_t::property_table_bytes(14)];  // 14 ID bits: 8192 LPIs at most
alignas(65536) static uint8_t pending[gic_t::pending_table_bytes(14)]; // one per CPU
static arm::gic::line lpi_lines[64];
(void)gic.try_init_lpis({lpi_lines, {props, props_bus}}, {pending, pending_bus});  // the boot CPU
(void)gic.try_init_cpu_lpis({other_pending, other_bus});                           // each other CPU

static arm::gicv3_its<gic_t> its(regs, 0x8'0000, gic, /*bus address of regs*/ 0x0800'0000);
(void)its.try_init({commands, devices, collections});  // queue, tables, a collection per CPU
(void)its.map_device(dev, 32, itt);                    // ITT of its.itt_bytes(32, info.itt_entry_size)
(void)its.map_event(dev, 0, 8192, cpu);                // EventID 0 of dev -> LPI 8192 on cpu
// A device writing EventID 0 to its.doorbell() now raises LPI 8192; its.trigger(dev, 0) does from software.
```

LPI configuration lives in the property table; a change reaches the GIC through `GICR_INVLPIR` when the
redistributors have DirectLPI, otherwise through the `gic::lpi_invalidator` the ITS installs (`INVALL` per
collection). Tables that a non-snooping GIC reads back as Non-shareable are switched to Non-cacheable and cleaned
to the point of coherency (`Sync::clean`) before the GIC is told. A Secure-world driver has no LPIs
(`error::permission_denied`); enabling them twice is `error::busy`.

## Virtualization

`gicv2_hyp` (the `GICH` frame) and `gicv3_hyp` (`ICH_*_EL2`, through an `arm64::`/`arm::gicv3_hyp_interface` policy)
have the same API: `probe` (list registers, priority bits), `try_init(controls)`, `inject(virtual_interrupt)` into a
free list register (`error::resource_exhausted` when none is free), `read_lr`/`write_lr`/`clear_lr`, `empty_lrs`,
`maintenance()` (which list registers finished, which are empty, `MISR`) and `retire(mask)`, `set_vmcr`, and
`save`/`restore` of a `gic::vcpu_state` for switching vCPUs. A `virtual_interrupt` with `hw` set is tied to a
physical INTID that the guest's EOI deactivates; the host keeps that interrupt active (split EOI and
`defer_deactivation`). The guest runs the ordinary `gicv2` (on the `GICV` frame) or `gicv3` (whose `ICC_*` accesses
the CPU redirects to `ICV_*`) with `init_distributor` and `init_private` off.

## Suspend, resume and CPU hotplug

Each driver saves what power loss erases into caller storage and writes it back. Saved: groups (and modifiers),
enables, active state, priorities, triggers, routing (`ITARGETSR`, `IROUTER` of both SPI ranges) and the control
registers; not pending state.

| | Call | Storage |
|---|---|---|
| CPU going offline | `save_cpu`, `try_disable_cpu`, then on GICv3 `try_sleep_cpu` (`GICR_WAKER.ProcessorSleep`, wait for `ChildrenAsleep`; Secure world or one Security state, else `permission_denied`: firmware does it) | `gicv2::cpu_context_words`, `gicv3::cpu_context_words()` |
| CPU back online | `restore_cpu`: wakes its redistributor, restores its SGIs/PPIs/extended PPIs, re-initializes its CPU interface, and re-enables its LPIs on the same tables if the redistributor lost them | as above |
| System suspend | additionally `save_distributor` before and `restore_distributor` after (on the boot CPU, before its `restore_cpu`); the ITS: `gicv3_its::save`/`restore(gicv3_its_context)`, which restarts the queue and remaps the collections | `distributor_context_words()` |
| vCPU switch | `gicv2_hyp`/`gicv3_hyp` `save`/`restore(vcpu_state)` | `hyp_info::list_regs` list registers |

## Barriers

`gic::native_sync` is the default `Sync` policy: the barrier before an SGI, `isb` after system-register writes,
`publish` (`dsb ishst`) before the GIC may read memory the CPU wrote, and `clean` for non-coherent tables. Host
tests pass a no-op policy.

## Tested on QEMU

`examples/baremetal_qemu_virt_gic` is a freestanding kernel that runs the drivers on QEMU's virt board, AArch64
and AArch32, GICv2 and GICv3, with and without `secure=on`. With Security it runs the checks in the Secure world,
hands the interrupts over, drops to the Non-secure world and runs them again through a Non-secure driver, while a
Secure timer interrupt is taken by the Secure driver underneath. Each world also checks split EOI and deferral in
both EOI modes, a save / power-loss / restore of the distributor and CPU contexts (with the redistributor put to
sleep where the world may), and on GICv3 the Non-secure world drives LPIs through the ITS. `run_matrix.sh` builds
and boots all eight combinations. The virtualization drivers are covered by the host tests only.

## Not covered

The GICv3 memory-mapped (legacy) CPU interface (`GICC` on a GICv3, for GICv2 software): GIC-500 and later do not
implement it, nor does QEMU. Two-level (indirect) ITS tables, GICv4 virtual LPIs and vPEs, and `GICD_SETSPI` MBIs.
