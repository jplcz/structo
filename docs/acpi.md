<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# ACPI tables

`structo::acpi` reads the tables in which the firmware of a PC, an Arm server or a RISC-V server describes the machine:
CPUs, interrupt controllers, PCI, NUMA nodes, timers, the console and IOMMUs. It neither allocates nor copies, and works
before there is an allocator. Where the machine is described by a device tree, use [`fdt_reader`](reference.md) instead.

| Header | Tables |
|---|---|
| `acpi/tables.hpp` | RSDP, RSDT and XSDT: finds the others |
| `acpi/madt.hpp` | `APIC`: CPUs; local and I/O APICs; GIC; PLIC, APLIC and IMSIC |
| `acpi/platform.hpp` | `FACP` (reset, PM timer, PSCI), `MCFG` (PCI Express), `HPET`, `SPCR` (console), `GTDT` (Arm's timers), `RHCT` (instruction sets of harts), `TPM2` |
| `acpi/topology.hpp` | `SRAT`, `SLIT` (NUMA), `PPTT` (cores, packages, caches) |
| `acpi/iommu.hpp` | `DMAR` (Intel), `IORT` (Arm), `RIMT` (RISC-V): which IOMMU a device is behind, and its ID there |

```cpp
namespace acpi = structo::acpi;

const my_map memory;                               // or acpi::identity_map, where all of it is mapped 1:1
RELOCO_ASSIGN_OR_RETURN(const auto tables, acpi::table_set<my_map>::open(memory, rsdp));

RELOCO_ASSIGN_OR_RETURN(const auto apic, tables.find("APIC"));
RELOCO_ASSIGN_OR_RETURN(const auto madt, acpi::madt::from(apic));
auto entries = madt.entries();
while (const auto cpu = entries.next<acpi::cpu>())
  if (cpu->enabled)
    add_cpu(cpu->uid, cpu->hardware_id);           // APIC ID, MPIDR or hart ID
```

The address of the RSDP comes from the boot loader: UEFI's configuration table (`boot::acpi_20_table_guid`), Limine,
Multiboot 2, or Linux's `boot_params`. On a PC with a BIOS, `find_rsdp` looks for it.

If physical memory is not mapped as it is, write a class with
`result<span<const std::byte>> map(std::uint64_t address, std::size_t size) const noexcept`. What it returned must stay
mapped while the tables are used: do not free `memory_kind::acpi_reclaimable` before.

`tables.find` checks length and checksum. A table that says it is longer than its map, an entry of size 0 or a loop
among entries ends the search and is never followed out of the table.

## What needs more than tables

The tables say nothing about how PCI slots are connected to interrupt pins (`_PRT`: use MSIs), how to turn the machine
off (`_S5`: Arm and RISC-V have PSCI and SBI), batteries, buttons, idle states (`_CST`) or devices on the board that are
not in a table. That is written in AML, a language that structo has no interpreter for. `fadt::dsdt` has the address of
the program, for one that does.

AMD's IOMMU table (`IVRS`) is not read, as there is no driver for it.

## Tests

`tests/test_acpi.cpp` has tables made by hand, and broken ones.
[`examples/baremetal_qemu_virt_acpi`](../examples/baremetal_qemu_virt_acpi/README.md) reads QEMU's on all architectures
and looks whether the hardware is where they say.
