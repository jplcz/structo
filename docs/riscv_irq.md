<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# RISC-V interrupt controller drivers: `plic`, `aplic`, `imsic`

| Header | What |
|---|---|
| `include/structo/arch/riscv/irq_common.hpp` | `irq::privilege`, `irq::line`, `irq::decode_fdt`, `irq::dispatch_result`, the `Hart` policies (`irq::single_hart`, `irq::machine_hart`), `irq::native_sync`, `msi_forwarder` |
| `include/structo/arch/riscv/plic.hpp` | `plic<Sync, Hart>`: the Platform-Level Interrupt Controller (RISC-V PLIC 1.0, SiFive's and its copies) |
| `include/structo/arch/riscv/aplic.hpp` | `aplic<Sync, Hart>`: one interrupt domain of the AIA's Advanced PLIC, direct or MSI delivery |
| `include/structo/arch/riscv/imsic.hpp` | `imsic<CsrInterface, Sync, Hart>`: the AIA's Incoming MSI Controller, the calling hart's interrupt file |
| `include/structo/arch/riscv/imsic_csr.hpp` | `machine_imsic_csr`, `supervisor_imsic_csr`: `*iselect`/`*ireg`/`*topei`, as `imsic`'s policy |

The three drivers work like the [GIC drivers](gic.md) and are adapted to [`hw::irqc_ref`](irqc_ref.md):
- `map_intr` takes a devicetree specifier:
  - one cell for the PLIC (the source);
  - two for the APLIC (the source and an `IRQ_TYPE_*` trigger).
- It also takes a flat source number (`irq_map_data::from_gsi`) or, on the IMSIC, an MSI identity (`from_msi`).
- `setup_intr` sets the trigger, gives the source a priority, routes it to the calling hart and enables it.
- Each driver also has its own per-source calls (`set_enabled`, `set_pending`, `set_priority`, `set_trigger`, `set_target`, getters).

## Privilege levels

A RISC-V interrupt controller serves machine level (firmware, a monitor, a bare-metal program) and supervisor level
(the kernel) separately, much as a GIC serves the Secure and the Non-secure world.

| | Machine level | Supervisor level |
|---|---|---|
| **PLIC** | The harts' M-mode contexts (`plic_config::level`) | Their S-mode contexts; leave `init_controller` off under firmware: the priorities are shared |
| **APLIC** | The root domain. It owns the sources and delegates them: `delegate(source, child)`, or `irqc_ref::assign_security_domain` with domain `child + 1` (`0` takes a source back). A delegated source is the child's: the root's calls on it are `permission_denied`. In MSI mode the root programs where the interrupt files are (`aplic_config::program_msi_addresses`). | A child domain: the sources delegated to it |
| **IMSIC** | `machine_imsic_csr`: `miselect`/`mireg`/`mtopei` | `supervisor_imsic_csr`: `siselect`/`sireg`/`stopei` |

## Storage comes from the caller, sized from the hardware

`probe()` finds what the hardware implements:
- **PLIC:** the sources whose priority register keeps a written value, and the priority bits.
- **APLIC:** the sources this domain can configure, the delivery modes and the `IPRIO` bits.
- **IMSIC:** the identities whose enable bit keeps a written 1.

Each takes the devicetree's count (`riscv,ndev`, `riscv,num-sources`, `riscv,num-ids`) as an upper bound. QEMU's
IMSIC traps an access past its last identity instead of reading zero, so the bound is not optional there.

`try_init` takes one `irq::line` per identity, index 0 included. It also takes what only the devicetree knows: the
PLIC's contexts (`plic_context`: hart and level per context, from `interrupts-extended`), the APLIC's hart indices
(`aplic_hart`) and the IMSIC's interrupt files (`imsic_hart`). CPU numbers (`assign_cpu`, `send_ipi` masks) are
hart IDs; the calling hart comes from the `Hart` policy. Supervisor level has no CSR for its hart ID; Linux keeps it
in `tp`.

## Using it

```cpp
namespace riscv = structo::arch::riscv;

// QEMU virt, aia=none: the PLIC at 0x0c00'0000; hart 0's contexts are 0 (M) and 1 (S).
structo::mmio_space_backend window(reinterpret_cast<void *>(0x0c00'0000), 0x60'0000);
structo::io_space_ref<structo::device_io_space> regs(window);
static riscv::plic<> plic(regs, 0);
static const riscv::plic_context contexts[] = {{0, riscv::irq::privilege::machine},
                                               {0, riscv::irq::privilege::supervisor}};
auto info = plic.probe(95);
static riscv::irq::line lines[1024];
(void)plic.try_init({}, {reloco::span(lines).first(info->sources + 1), contexts}, 95);

structo::hw::irqc_ref pic(plic);
auto uart = pic.map_intr(structo::hw::irq_map_data::from_gsi(10));
(void)pic.setup_intr(*uart, {}, on_uart);
// Supervisor external interrupt (scause 9):
(void)plic.dispatch();   // claim, call the handler, complete; until nothing is pending
```

With the AIA in MSI mode, the APLIC domain and the IMSIC of the same level work together:

```cpp
static riscv::imsic<riscv::supervisor_imsic_csr> imsic(imsic_regs, {}, 0x2800'0000);
(void)imsic.try_init({}, {imsic_lines, files}, 255);
riscv::aplic_config cfg;
cfg.delivery = riscv::aplic_delivery::msi;          // source s -> identity s + cfg.eiid_base
(void)aplic.try_init(cfg, {aplic_lines, harts}, 95);
(void)aplic.connect(imsic);                          // imsic.dispatch() runs the APLIC's handlers
// External interrupt: imsic.dispatch().
```

`imsic::send_ipi` pends an identity in other harts' interrupt files. `msi_address(hart)` is where a device writes an
identity to interrupt that hart. An interrupt file belongs to one hart: each hart sets up the identities it takes.

## Ending interrupts, and handing them to a thread

`dispatch()` claims each interrupt, calls its handler and ends it:
- **PLIC:** it completes the interrupt.
- **APLIC in MSI mode:** it pends a level source that is still asserted again, as the specification asks of software.
- **IMSIC and APLIC in direct mode:** there is nothing to end.

An interrupt claimed with no handler is masked, so a level-triggered source cannot keep the hart in `dispatch()`.

A handler that leaves the work to a thread calls `defer_to_thread()`:
- **PLIC:** the interrupt stays claimed. A new request is held by the gateway until completion.
- **APLIC and IMSIC:** the source is masked. An MSI or edge that arrives meanwhile stays pending.

`complete_deferred(id, unmask)`, which `irqc_ref::post_ithread` calls, finishes it. `pre_ithread` masks it, for a
dispatch loop of the caller's own.

## Suspend, resume and hart hotplug

| | Hart going offline / back | System suspend / resume |
|---|---|---|
| **PLIC** | `save_hart` (its context's enables and threshold), `try_disable_hart` (threshold at maximum), `restore_hart` | `save` / `restore`: every priority and every context of the driver's level |
| **APLIC** | direct mode: `save_hart` (the IDC's delivery and threshold), `try_disable_hart`, `restore_hart` | `save` / `restore`: `domaincfg`, every `sourcecfg` (delegations included) and `target`, the enables, the MSI addresses it programs; a parent before its children |
| **IMSIC** | `save_hart` / `restore_hart`: delivery, threshold, enables and the pending bits (MSIs are edges: lost otherwise; pending bits that arrived since are kept) | everything is per hart: as for hotplug |

Storage is sized by `context_words()` and `hart_context_words()`. Wired sources' pending state is not saved: a level
source is re-asserted by its device.

## Tested on QEMU

`examples/baremetal_qemu_virt_riscv_irq` is a freestanding kernel that runs the drivers on QEMU's virt board (RV64
and RV32, `-bios none`).
- **Board configurations:**
  - `aia=none`: the PLIC.
  - `aia=aplic`: the APLIC in direct mode.
  - `aia=aplic-imsic`: the APLIC in MSI mode with IMSICs.
- **Machine-level phase:**
  - the 16550's and the RTC's interrupts;
  - software-pended interrupts, masking and unmasking;
  - IPIs;
  - deferral to a thread;
  - save / power loss / restore of the contexts.
- **Hand-over:** machine level delegates sources to the supervisor-level domain, keeps the RTC for itself and drops
  to S-mode.
- **Supervisor-level phase:** the same checks through supervisor-level drivers, while the RTC's interrupt is taken
  by M-mode underneath.

`run_matrix.sh` boots all six combinations.

## Not covered

- Guest interrupt files and the hypervisor side of the AIA:
  - `vsiselect`/`vstopei`;
  - `hgeie`/`hgeip`;
  - the APLIC's guest index in MSI targets.
- `genmsi`.
- The APLIC's big-endian mode.
- The AIA's major-interrupt priorities (`*iprio`, `*topi`).
- Vendor PLIC extensions (Andes and T-Head trigger registers).
