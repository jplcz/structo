# TrustZone blocks: TZASC-400 and TZPC (`sim/blocks/`, `arch/arm/`)

Behavioural models of the Arm CoreLink **TZC-400** (TZASC-400) and a BP147-style **TZPC**, built on the
[hardware block simulator](sim.md), plus the matching **drivers** in `arch/arm/` that run unchanged against the
models (e.g. in a QEMU pseudo-driver) or against real hardware. Register layouts live once, in the driver headers
(`structo::arch::arm::tzc400`, `structo::arch::arm::tzpc_regs`), and the models include them.

| Header | Contents |
|---|---|
| `arch/arm/tzasc400.hpp` | `tzc400::` register map and fields; `tzasc400` driver (probe, action, gates, regions, fail records) |
| `arch/arm/tzpc.hpp` | `tzpc_regs::` register map; `tzpc` driver (secure RAM size, per-peripheral protection bits) |
| `sim/blocks/tzasc400.hpp` | `sim::tzasc400` model, `sim::tzasc400_guard` (protected target), `tz_verdict` |
| `sim/blocks/tzpc.hpp` | `sim::tzpc` model |
| `sim/bus_io_space.hpp` | `sim::bus_io_space<Bus>`: lets an `io_space_ref` driver talk to a simulated bus |

Everything is freestanding (no allocation, exceptions or libc); callbacks are raw function pointers.

## Wiring a driver to the models

```cpp
// The fabric the CPU sees. 8 mappings, 4 filters.
structo::sim::bus<8, 4> bus;

structo::sim::tzasc400 tzc;                  // defaults: 4 filters, 9 regions, 40-bit addresses
structo::sim::tzpc pc;

// dram_device: your structo::sim::device modelling the memory behind the controller (see device.hpp).
// The guard sits in front of it, behind TZC filter 0, and applies the exact hardware reaction.
structo::sim::tzasc400_guard guard(tzc, dram_device, 0);

(void)bus.try_map(0x1200'0000, tzc.registers());          // the TZC-400's 4 KiB register page
(void)bus.try_map(0x0a00'0000, pc.registers());           // the TZPC's register page
(void)bus.try_map(0x8000'0000, guard.as_device("dram"));  // guarded DRAM; window size = dram_device's

// The initiator the driver runs as: secure world, master id 0.
structo::sim::bus_io_space<structo::sim::bus<8, 4>> secure(bus, structo::sim::security_state::secure, 0);
structo::io_space_ref<structo::device_io_space> regs(secure);

// Same driver classes as on real hardware; the second argument is the register page's *bus* address.
structo::arch::arm::tzasc400 tzc_drv(regs, 0x1200'0000);
structo::arch::arm::tzpc pc_drv(regs, 0x0a00'0000);

// Reads BUILD_CONFIG; must precede region/filter operations.
(void)tzc_drv.probe();

// Background region 0: secure world read+write; non-secure NSAID read mask 0, write mask 0 (no access).
(void)tzc_drv.try_configure_background(structo::arch::arm::tzc400::region_sec::read_write, 0, 0);

structo::arch::arm::tzc400::region_config nsdram;
nsdram.base = 0x8000'0000;                                  // inclusive start, multiple of 32 KiB
nsdram.size = 0x10'0000;                                    // bytes, non-zero multiple of 32 KiB
nsdram.secure = structo::arch::arm::tzc400::region_sec::read_write;
nsdram.nsaid_read = 0b11;                                   // bit n: NSAID n may read
nsdram.nsaid_write = 0b01;                                  // bit n: NSAID n may write
nsdram.filters = 0x1;                                       // apply on filter 0 only
(void)tzc_drv.try_configure_region(1, nsdram);              // region 1 (regions are 1..8)

// Violations: bus error + interrupt. Gates are open after reset; closing one blocks everything on it.
(void)tzc_drv.try_set_action(structo::arch::arm::tzc400::action::error_interrupt);

// In the tzc_int handler: which filter failed, what, and clear to re-arm.
auto status = tzc_drv.try_interrupt_status();               // bit n: filter n recorded a failure
auto fail = tzc_drv.try_read_failure(0);                    // address, write?, non-secure?, master id
(void)tzc_drv.try_clear_interrupts(0x1);
```

Route `tzc.irq()` (an `irq_out`) to your interrupt controller model with `tzc.irq().connect(&sink, &ctx)`.

## TZASC-400 rule set

**Structure.** Up to 4 *filters* (memory ports) share one *region table* of up to 9 regions. Region 0 is the
background region and always matches; regions 1..8 are programmable windows. A region is *enabled on* filter `n`
when `ATTRIBUTES[n]` is set. `tzasc400_config` clamps filters to 1..4, regions to 1..9, address width to 1..64
(reported in `BUILD_CONFIG`; registers of absent filters/regions read as zero and ignore writes).

**Region match.** For a transaction on filter `f`, the highest-numbered region that is enabled on `f` and contains
the address wins (inclusive `[base, top]`, 32 KiB granule: the low 15 bits of `BASE_LOW` read 0, of `TOP_LOW`
read 1); no match means region 0. A region with `base > top` never matches. The whole transaction is judged by its
start address.

**Permission.**
- *Secure world* (secure, realm and root initiators): allowed iff the region's `ATTRIBUTES[30]` (read) /
  `[31]` (write) permits it.
- *Non-secure*: NSAID = `txn.master & 0xf`; allowed iff bit `NSAID` is set in `ID_ACCESS[15:0]` (reads) or
  `ID_ACCESS[31:16]` (writes).
- A **closed gate** (`GATE_KEEPER`) blocks every access on that filter, treated as a violation.

**Reset values (model choices where the TRM leaves latitude).** Gates open; `ACTION` = 0; region 0 =
`ATTRIBUTES` `0xC000000F` (secure read+write, all filters), `ID_ACCESS` `0xFFFFFFFF` (all NSAIDs allowed), base 0,
top all-ones; regions 1..8 disabled. Reset (`tzasc400::reset()`, also via the bus) restores all of this and drops
the interrupt.

**Violation handling.** A blocked access is recorded for its filter: if `INT_STATUS[f]` is clear, the failing
address (`FAIL_ADDRESS_LOW/HIGH`), `FAIL_CONTROL` (bit 24 = write, bit 21 = non-secure) and `FAIL_ID` (master id)
are captured and `INT_STATUS[f]` set; if it is already set, only the overrun bit `INT_STATUS[16+f]` is set and
the first record is kept. `INT_CLEAR[f]` (write 1) clears both bits and re-arms the record.

**`ACTION`.** Bit 0: respond with a bus error (`tz_verdict::block_error`); clear: answer OKAY, reads return 0 and
writes are dropped (`block_silent`). Bit 1: drive the interrupt output high while any enabled filter's
`INT_STATUS` bit is set.

**Registers** (offsets in `tzc400::`): `BUILD_CONFIG` 0x000 (RO), `ACTION` 0x004, `GATE_KEEPER` 0x008 (request
[3:0] RW, status [19:16] RO, settles immediately), `SPECULATION_CTRL` 0x00C, `INT_STATUS` 0x010 (RO),
`INT_CLEAR` 0x014 (write-only), fail registers 0x020 + 0x10·filter, region registers 0x100 + 0x20·region
(`BASE_LOW/HIGH`, `TOP_LOW/HIGH`, `ATTRIBUTES`, `ID_ACCESS`; region 0 base/top and filter enables are read-only),
PID/CID 0xFD0..0xFFC (part number 0x460). Sub-word accesses work like any `reg_bank`.

**Register access.** The register page rejects non-secure initiators with `bus_status::denied`
(`set_secure_only_registers(false)` opts out, e.g. for a test that wants raw access).

**Two data-path styles.** `tzasc400_guard` wraps the target device and gives the exact reactions above; it needs
absolute addresses, so map it on the bus the regions are programmed for. `tzasc400::attach(bus, filter)` adds a
bus filter instead; a filter can only deny, so *every* blocked access ends in `bus_status::denied` regardless of
`ACTION` (recording and interrupt still happen). `tzasc400::check()` is the underlying call for custom glue.

## TZPC rule set

**Structure.** Three DECPROT banks of 32 protection bits cover 96 peripherals (`p` → bank `p/32`, bit `p%32`);
**bit = 1 means non-secure accesses are permitted**, reset is 0 (secure-only). Per bank: status at
`0x800 + 0xC·bank` (RO), set at +4 and clear at +8 (write-1 triggers; both read as 0 and store nothing).
`R0SIZE` (0x000, 10 bits) is the secure on-chip RAM size in 4 KiB units, reset `0x200` (2 MiB).
PERIPHID0..3 at 0xFE0 hold model values; PCELLID0..3 at 0xFF0 read the standard `0xB105F00D`.

**Register access.** Non-secure initiators are denied on the register page (`set_secure_only_registers(false)`
opts out).

**Outputs.** `set_change_hook(fn, ctx)` calls `fn(ctx, bank, status)` whenever a bank's status actually changes,
and for every bank after a reset; wire it to your firewall/peripheral-gate model. `try_decprot()`,
`try_is_non_secure()` and `secure_ram_size()` query the state.

**Enforcement.** `try_map_peripheral(id, base, size)` registers up to 32 address ranges; `attach(bus)` then adds a
bus filter that refuses (`bus_status::denied`) non-secure transactions inside the range of a peripheral whose bit is
0. Secure/realm/root initiators and unmapped addresses always pass.

```cpp
structo::sim::tzpc pc;
structo::sim::bus<8, 2> pbus;

// Peripheral 5 is a UART at 0x0900'0000 (4 KiB). Bit 5 of DECPROT bank 0 governs it.
(void)pc.try_map_peripheral(5, 0x0900'0000, 0x1000);
(void)pbus.try_map(0x0900'0000, uart_device);          // uart_device: your structo::sim::device
(void)pbus.try_map(0x0a00'0000, pc.registers());
(void)pc.attach(pbus);                                  // from now on non-secure -> UART is denied until bit 5 is set

// Secure-world driver opens the UART to the non-secure world.
(void)pc_drv.try_set_non_secure(5);                     // pc_drv: structo::arch::arm::tzpc bound as shown above
```

## `bus_io_space`

`bus_io_space<Bus>(bus, state, master)` is an `io_space_traits` backend that issues each access on `bus` as a fixed
initiator, so any driver written against `io_space_ref<device_io_space>` runs on the simulation. `set_initiator()`
switches identity (e.g. to play the non-secure OS). Failures map to `reloco::error`: `decode_error` →
`not_found`, `denied` → `permission_denied`, `bad_access` → `invalid_argument`.

## Notes and limits

- Models are single-threaded and not copyable/movable; devices made from them must not outlive them.
- Register identification values are model values; field positions follow the TRM as best known — check against
  the exact IP revision before relying on bit-exactness.
- TZC-400 features not modelled: per-filter fail-reaction differences, the 4 KiB region-granule option, realm
  (RME) address-space protection, and dynamic gate-keeper latency.
- Tests: `tests/test_sim_tz.cpp` runs the real drivers against the models.
