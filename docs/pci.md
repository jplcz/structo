<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# PCI and PCI Express (`pci/`)

`structo/pci/` finds the functions behind a PCI host, gives them bus numbers and addresses, and sets up their
interrupts. It allocates nothing, does not recurse, and knows no particular host bridge.

| Header | What it has |
|---|---|
| `pci/config_space.hpp` | `address`, `config_ref`, the ECAM backend `ecam`, register and class constants |
| `arch/x86/pci_config_port.hpp` | `pci_config_port`: configuration space through ports `0xCF8`/`0xCFC` |
| `pci/function.hpp` | `function`: identity, capabilities, BARs, MSI, MSI-X; `msix_table` |
| `pci/enumerate.hpp` | `scan()`, `assign_resources()`, `locate_resources()`, `swizzle_intx()` |
| `pci/fdt_ranges.hpp` | `parse_fdt_ranges()`: host windows from a devicetree |

## Configuration space

`config_ref` is an [`io_space_ref`](io_space_ref.md) with its own address space, so a host with its own access method
only specializes `io_space_traits`. Most hosts need no more than ECAM:

```cpp
structo::mmio_space_backend window(ecam_virt, 256u << 20); // unsafe: ecam_virt must map the window
structo::io_space_ref<structo::device_io_space> regs(window);
structo::pci::ecam<> ecam(regs, 0, first_bus, last_bus);
structo::pci::config_ref config(ecam);
```

## Finding and placing devices

```cpp
reloco::array<structo::pci::device, 32> storage{};
reloco::external_vector<structo::pci::device> devices{reloco::span(storage)};
RELOCO_RETURN_IF_ERROR(structo::pci::scan(config, {}, devices));
RELOCO_RETURN_IF_ERROR(structo::pci::assign_resources(config, windows, devices));
```

`windows` are the address ranges the host forwards: `parse_fdt_ranges()` reads them from a devicetree. Each BAR then
has a bus address (`bars[n].decoded.address`) and the address the CPU maps (`bars[n].cpu_address`).

Where firmware has already done this (a PC, a UEFI board), scan with `assign_buses = false` and call
`locate_resources()` in place of `assign_resources()`.

How BARs are placed:

- 64-bit prefetchable BARs go to the `memory64` window, if every bridge above them can forward it; all other memory
  goes below 4 GiB.
- Larger BARs go first, so alignment leaves no holes.
- Bus address 0 is never given out: devices read it as "not assigned".
- I/O BARs that fit nowhere stay unassigned. Memory that does not fit is an error, reported before anything changes.

A BAR's size is found by writing to it, so nothing may use a device during `scan()`.

Not supported: SR-IOV virtual functions, ARI, hot plug, expansion ROMs.

## Interrupts

```cpp
const structo::pci::function fn(config, dev.where);
if (auto msix = fn.find_msix(); msix && *msix) {
  structo::pci::msix_table<> table(bar_regs, (*msix)->table_offset, (*msix)->vectors);
  RELOCO_RETURN_IF_ERROR(table.set(0, {its.doorbell(), event_id}));
  RELOCO_RETURN_IF_ERROR(fn.enable_msix(**msix));
}
RELOCO_RETURN_IF_ERROR(fn.set_command(structo::pci::command::bus_master));
```

A message is an address and a value. On Arm they are the ITS's doorbell and an event mapped for
`dev.where.requester_id()` ([gic.md](gic.md)); on RISC-V, `imsic::msi_address()` and an interrupt identity
([riscv_irq.md](riscv_irq.md)). An interrupt is a memory write by the device, so it needs `command::bus_master`.

For the old INTx pins, apply `swizzle_intx()` once per bridge and look the result up in the host's `interrupt-map`.

## Trying it

[`examples/baremetal_qemu_virt_drivers`](../examples/baremetal_qemu_virt_drivers/README.md) runs this on QEMU's `virt`
board.
