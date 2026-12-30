<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# SATA (`hw/ahci.hpp`)

`hw::ahci_controller<Env>` drives an AHCI controller, and an `hw::ahci_port<Env>` the disk or the CD/DVD drive on one
of its ports, as a disk for [`block_device_ref`](block_device_ref.md).

```cpp
fn.set_command(structo::pci::command::bus_master);      // see pci.md; the class is pci::class_code::ahci, and BAR 5
structo::hw::ahci_controller<env> ahci(bar5_regs, my_env); // `env` as for NVMe: a clock, a barrier and a pause
RELOCO_RETURN_IF_ERROR(ahci.start());
for (unsigned i = 0; i < ahci.max_ports; ++i) {
  if (!ahci.has_port(i))
    continue;
  structo::hw::ahci_port<env> port(ahci, i, dma);       // dma: at least port.dma_bytes(), coherent, one per port
  if (const auto started = port.start(); !started)
    continue;                                           // no_such_device: nothing is connected
  structo::hw::block_device_ref disk(port);
}
```

It is meant for boot loaders and small kernels: one command at a time on each port, and every call waits for its
result. Data goes through a 128 KiB bounce buffer, so any memory can be read into.

- `port.info()` has the model, the serial number, the size, and whether it is an SSD. CD/DVD drives are read-only and
  have blocks of 2048 bytes, for [`fs/iso9660.hpp`](read_only_filesystems.md).
- `start()` waits for a disk's motor and for a drive to recognize its disc; `ahci_options` has the times.
  `error::not_found` means that there is no disc.
- To sleep in place of polling, set `ahci_options::interrupts` and let `Env::relax()` wait for the controller's
  interrupt. With MSI the handler has nothing to do. A wired interrupt stays pending until the port that waits has
  looked: the handler calls `ahci.silence()`, and the next wait turns interrupts on again.
- Writes are durable after `try_flush()`. Call `stop()` on each port before power-off or before an OS takes over.
- After a read or write error the port goes on. After `error::timed_out`, or when the drive was unplugged, every call
  fails until `port.start()`.
- Different threads can use different ports, except with interrupts from a wired line; one port has no lock.
- Not supported: port multipliers, queued commands (NCQ), hot-plug events, disks without DMA or LBA.
