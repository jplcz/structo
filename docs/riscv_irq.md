<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# RISC-V interrupt controller drivers: `plic`, `aplic`, `imsic`, ACLINT and CLINT

| Header | What |
|---|---|
| `include/structo/arch/riscv/irq_common.hpp` | `irq::privilege`, `irq::line`, `irq::decode_fdt`, `irq::dispatch_result`, the `Hart` policies (`irq::single_hart`, `irq::machine_hart`), `irq::native_sync`, `msi_forwarder` |
| `include/structo/arch/riscv/plic.hpp` | `plic<Sync, Hart>`: the Platform-Level Interrupt Controller (RISC-V PLIC 1.0, SiFive's and its copies) |
| `include/structo/arch/riscv/aplic.hpp` | `aplic<Sync, Hart>`: one interrupt domain of the AIA's Advanced PLIC, direct or MSI delivery |
| `include/structo/arch/riscv/imsic.hpp` | `imsic<CsrInterface, Sync, Hart>`: the AIA's Incoming MSI Controller, the calling hart's interrupt file |
| `include/structo/arch/riscv/imsic_csr.hpp` | `machine_imsic_csr`, `supervisor_imsic_csr`: `*iselect`/`*ireg`/`*topei`, as `imsic`'s policy |
| `include/structo/arch/riscv/aclint.hpp` | `aclint_mtimer<Hart>`: `mtime` and the harts' machine timers; `aclint_swi<Level, ...>` (`aclint_mswi`, `aclint_sswi`): software interrupts as IPIs ([below](#aclint-and-clint-timers-and-ipis)) |
| `include/structo/arch/riscv/clint.hpp` | `clint<Sync, Hart>`: the SiFive CLINT, an MSWI and an MTIMER at fixed offsets |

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

## ACLINT and CLINT: timers and IPIs

The ACLINT splits the core-local interruptor into devices; the older SiFive CLINT (`sifive,clint0`) is an MSWI at
`+0x0` and an MTIMER at `+0x4000` (`mtime` at `+0xBFF8`), which `clint<>` composes.

| Device | Driver | Interfaces | Interrupt |
|---|---|---|---|
| MTIMER (`riscv,aclint-mtimer`) | `aclint_mtimer<Hart>` | `hw::timer_ref` (the calling hart's timer), `hw::time_source_ref` and `hw::clock_ref` (`mtime`) | machine timer, `mcause` 7 → `handle_interrupt()` |
| MSWI (`riscv,aclint-mswi`) | `aclint_mswi<Sync, Hart>` | `hw::irqc_ref` with `send_ipi` | machine software, `mcause` 3 → `dispatch()` |
| SSWI (`riscv,aclint-sswi`) | `aclint_sswi<Sync, Hart, Csr>` | `hw::irqc_ref` with `send_ipi` | supervisor software, `scause` 1 → `dispatch()` |

What only the devicetree knows is passed in: the timebase (`aclint_mtimer_config::frequency_hz`), the MTIMER's two
`reg` entries (`aclint_mtimer_layout`: `mtime`, then the compares), and the harts in `interrupts-extended` order,
which is how the devices index their registers. Storage is the caller's: an `aclint_timer_slot` per hart for the
timer; an `irq::line` per IPI identity and an `aclint_ipi_word` per hart for the IPIs.

```cpp
namespace riscv = structo::arch::riscv;
static const std::uint32_t harts[] = {0, 1};
static riscv::clint<riscv::irq::native_sync, riscv::irq::machine_hart> clint(regs, 0);  // QEMU virt: 0x0200'0000

static riscv::aclint_timer_slot slots[2];
(void)clint.timer.try_init({10'000'000}, {harts, slots});
structo::hw::timer_ref timer(clint.timer);
(void)timer.set_callback(tick);
(void)timer.start_periodic(reloco::duration::from_millis(1));      // on the calling hart

static riscv::irq::line lines[1 + 4];
static riscv::aclint_ipi_word pending[2];
(void)clint.ipi.try_init({4}, {lines, harts, pending});            // IPI identities 1 .. 4
structo::hw::irqc_ref ipis(clint.ipi);
// mcause 7: clint.timer.handle_interrupt();  mcause 3: clint.ipi.dispatch();
```

- **The timer** acts on the calling hart's compare register: one driver serves every hart (`is_per_cpu`). It is
  driven by `handle_interrupt` (enable `mie.MTIE`), or polled by `try_wait`/`wait`, which compare `mtime` with the
  deadline themselves. Periodic timers re-arm from the previous deadline, so they do not drift; whole periods that
  were missed are skipped. Compares are written in the specification's 32-bit sequence, so no intermediate value
  fires early. If the compare register was changed under the driver and interrupts before the deadline,
  `handle_interrupt` puts the deadline back.
- **IPIs:** a software interrupt carries no number, so up to 31 identities share it. `send_ipi` sets the
  identity's bit in each target's pending word, then raises the target's interrupt; `dispatch` clears the
  interrupt, takes the word and calls the handlers, lowest identity first. A mask (`disable_intr`) applies on every
  hart; a masked identity stays pending and is raised again when unmasked. Deferral works as for the other drivers.
- **Privilege:** the MTIMER and MSWI are machine-level. Supervisor level reads `mtime` through the `time` CSR, and
  its timer comes from SBI or Sstc's `stimecmp`, neither of which is here. The SSWI is the supervisor level's: the
  receiver clears `sip.SSIP` through the `Csr` policy.
- **Suspend and hotplug:**

  | | Hart going offline / back | System suspend / resume |
  |---|---|---|
  | **MTIMER** | `save_hart` (its compare), `try_disable_hart` (disarmed), `restore_hart`: a deadline that passed meanwhile fires at once | `save` / `restore`: `mtime` and every compare; `mtime` is written back only if the counter was reset, so it never runs backwards |
  | **MSWI / SSWI** | `save_hart`, `try_disable_hart`, `restore_hart`: raised again if it was raised, or if IPIs were sent to the hart while it was off | `save` / `restore`: the identities' masks |

## Tested on QEMU

`examples/baremetal_qemu_virt_riscv_irq` is a freestanding kernel that runs the drivers on QEMU's virt board (RV64
and RV32, `-bios none`).
- **Board configurations:**
  - `aia=none`: the PLIC.
  - `aia=aplic`: the APLIC in direct mode.
  - `aia=aplic-imsic`: the APLIC in MSI mode with IMSICs.
  - Each with `aclint=off` (a CLINT) and `aclint=on` (MTIMER, MSWI and SSWI devices; with the IMSICs, only the
    MTIMER), found through the devicetree QEMU passes.
- **Machine-level phase:**
  - the 16550's and the RTC's interrupts;
  - software-pended interrupts, masking and unmasking;
  - IPIs;
  - deferral to a thread;
  - save / power loss / restore of the contexts;
  - the machine timer through `timer_ref` (one-shot, periodic, cancelled, polled, across hart hotplug and a
    suspend that resets `mtime`), and `mtime` as a time source and clock;
  - MSWI IPIs: several identities on one software interrupt, masking, deferral, hart hotplug.
- **Hand-over:** machine level delegates sources to the supervisor-level domain, keeps the RTC for itself and drops
  to S-mode.
- **Supervisor-level phase:** the same checks through supervisor-level drivers, with SSWI IPIs, while the RTC's
  interrupt is taken by M-mode underneath.

`run_matrix.sh` boots all twelve combinations.

## Not covered

- Guest interrupt files and the hypervisor side of the AIA:
  - `vsiselect`/`vstopei`;
  - `hgeie`/`hgeip`;
  - the APLIC's guest index in MSI targets.
- `genmsi`.
- The APLIC's big-endian mode.
- The AIA's major-interrupt priorities (`*iprio`, `*topi`).
- Vendor PLIC extensions (Andes and T-Head trigger registers).
- Supervisor-level timers (SBI `set_timer`, Sstc `stimecmp`) and the ACLINT's optional separate `mtime` per hart
  group (`aclint_mtimer` reads one `mtime`).
