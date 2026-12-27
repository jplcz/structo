<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# IOMMUs (`iommu/`)

An IOMMU translates the addresses devices use, so a device reaches only the memory it was given.

| Driver | Hardware | Page tables |
|---|---|---|
| `iommu::smmuv3` | Arm SMMUv3, 32- and 64-bit CPUs | `arm_stage1`, `arm_stage2` |
| `iommu::riscv_iommu` | RISC-V IOMMU, RV32 and RV64 | `riscv_first_stage`, `riscv_second_stage` |
| `iommu::vtd` | Intel VT-d, i386 and x86-64 | `vtd_second_stage` |

All have the same calls. `Env` is a clock, a barrier and a pause, as for [NVMe](nvme.md):

```cpp
using namespace structo;

iommu::smmuv3<env> smmu(regs, dma, my_env);       // dma: at least dma_bytes(devices)
RELOCO_RETURN_IF_ERROR(smmu.start());             // from here on, all DMA is refused

iommu::page_table<iommu::arm_stage1, arch::table_arena<phys>> table(arena);
RELOCO_ASSIGN_OR_RETURN(const auto shape, smmu.shape(iommu::arm_stage1::kind));
RELOCO_RETURN_IF_ERROR(table.try_init(shape, 1)); // domain 1
RELOCO_RETURN_IF_ERROR(iommu::map(smmu, table, 0x1000'0000, buffer, 65536, iommu::access::read_write));
RELOCO_RETURN_IF_ERROR(smmu.attach(device.where.requester_id(), table.domain()));
```

- **Change tables with `iommu::map()` and `iommu::unmap()`.** They also tell the IOMMU: when `unmap()` returns, no
  device reaches the memory any more. `page_table::map()` alone does not do that.
- **Order.** Destroy a table only after `detach()` of every device that uses it.
- **Faults.** `poll_fault()` returns what was refused: the device, the address, and why. Hardware drops faults when many
  arrive at once.
- **Trusted devices** can skip translation with `bypass()`.
- **Caches.** If `coherent()` is false, the IOMMU does not see the CPU's caches: map `dma` uncached and give the table's
  `Memory` a `sync_entries()` (`iommu/page_table.hpp`).
- **MSIs** are DMA writes. On Arm and RISC-V, map the doorbell page into the device's domain. On x86 they are not
  translated: set `vtd_options::remap_interrupts`, or a device can raise any vector.
- Nothing is locked.

The drivers do not read ACPI or devicetree tables: which IOMMU a device is behind and by which ID, and memory that
firmware's devices keep using (`RMRR` and the like), is for the caller to find out.

Not supported: AMD's IOMMU, VT-d without an invalidation queue, PASIDs, ATS and PRI, translation in two stages at once,
RISC-V MSI page tables and units with Sv32 only.

[`examples/baremetal_qemu_virt_iommu`](../examples/baremetal_qemu_virt_iommu) runs all three on QEMU. To give a device to
a guest, see [PCI passthrough](pci_passthrough.md).
