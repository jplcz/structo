<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# PCI passthrough (`hypervisor/pci_passthrough.hpp`)

Gives a PCI function to a guest. The guest uses the function's memory BARs directly, and an [IOMMU](iommu.md) limits the
function to the guest's memory. `passthrough_function` emulates the configuration space, `passthrough_msix` the MSI-X
table.

```cpp
hypervisor::passthrough_function fn(config, device);     // device: from pci::scan()
RELOCO_RETURN_IF_ERROR(fn.reset(my_env));                // or start(), if it cannot be reset
RELOCO_RETURN_IF_ERROR(iommu.attach(device.where.requester_id(), guest_table.domain()));

// A trap in the guest's configuration space:
RELOCO_ASSIGN_OR_RETURN(const auto changed, fn.write(offset, size, value));
```

After each write, look at what changed:

- `passthrough_change::memory`: map or unmap every `fn.bar(i)` in the guest's second stage.
- `passthrough_change::interrupts`: the guest changed its MSI or MSI-X setup. Allocate a host interrupt, pass its message
  to `enable_msi()` or `passthrough_msix::set_host()`, and inject the guest's when it arrives.

Trap the pages of the MSI-X table: `passthrough_msix::trap_offset()` and `trap_size()` say which.

Mind that:

- Functions the IOMMU cannot tell apart, or that can reach each other below a bridge without access control services,
  must go to the same guest.
- A BAR smaller than a page shares the page with others. Trap it, and forward only what is inside.
- On x86, turn on interrupt remapping first.
- Reset the function before the next owner gets it: it may hold the guest's data.

INTx, I/O port BARs, expansion ROMs and extended capabilities are not passed on: the guest does not see them.
