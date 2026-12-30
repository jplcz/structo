<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_virt_drivers`

A freestanding AArch64 test kernel that runs structo's device drivers on the device models of QEMU's `virt` board. It
is a standalone CMake project and shares its startup code with
[`baremetal_qemu_virt_gic`](../baremetal_qemu_virt_gic/README.md).

```sh
./run.sh            # builds into ./build and boots it; exits with the number of failed checks
```

Needs `aarch64-linux-gnu-g++`, `qemu-system-aarch64`, `curl`, `python3`, and a `reloco` checkout next to `structo` (or
`-DRELOCO_INCLUDE_DIR=...`).

## What it checks

- **Board**: GICv3 with LPIs and the ITS; every PCI device numbered and its BARs placed.
- **PCI** ([docs/pci.md](../../docs/pci.md)), on QEMU's `edu` device behind a root port: registers through its BAR, an
  MSI delivered through the ITS, DMA in both directions.
- **virtio-net** ([docs/virtio_drivers.md](../../docs/virtio_drivers.md)) over PCI: ARP answered by QEMU's user-mode network, polled and
  with an MSI-X interrupt per answer.
- **TCP** ([docs/tcp.md](../../docs/tcp.md)) over that: 200 kB through a program on the host and back, and an HTTP
  server in the kernel that `curl` on the host asks.
- **NVMe** ([docs/nvme.md](../../docs/nvme.md)): a disk image read, written and read back, polled and with interrupts.
- **SATA** ([docs/ahci.md](../../docs/ahci.md)): the same with a disk on an AHCI controller, and a CD read.
- **USB** ([docs/usb_host.md](../../docs/usb_host.md)): `bootldr::usb_stack` on xHCI (with MSI-X) and on OHCI, each
  with a disk behind two hubs, read and written; a keyboard and a mouse ([docs/hid.md](../../docs/hid.md)), operated
  by `run.sh` through the QEMU monitor.
