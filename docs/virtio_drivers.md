<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Virtio drivers, and virtio over PCI

[virtq.md](virtq.md) describes the queues and the device functions a hypervisor offers its guests. This page is about
the other end, a kernel using a virtio device, and about the PCI interface of both.

## DMA memory

Drivers take their rings and buffers from one `dma_region`: memory the caller owns, seen by the CPU as a span and by
the device at a bus address. It must be coherent, as drivers do no cache maintenance.

## Virtio-net

```cpp
auto transport = structo::virtio::pci_transport<>::try_create(fn, bars); // or mmio_transport<>::try_create(regs)
using driver_t = structo::virtio::virtio_net_driver<structo::virtio::pci_transport<>>;
static driver_t::workspace work;
auto drv = driver_t::try_create(*transport, work, dma); // at least driver_t::dma_bytes()
structo::hw::ethernet_nic<driver_t> nic(*drv);          // from here on like any other network card
```

It polls unless `virtio_net_options` names MSI-X vectors. See [ethernet_nic.md](ethernet_nic.md) for what goes on top
and [pci.md](pci.md) for finding the device.

The default `Barriers` order memory between CPUs, which an emulated device needs. For a virtio device in hardware,
pass barriers that reach it.

`virtio_net_function` is the device for a hypervisor: guest frames go to its `Link`, frames for the guest in through
`try_input()` and then `try_kick(0)`.

## Writing a driver

A driver is a template over the transport. `begin_setup()` resets the device and agrees on features, `enable_queue()`
turns each queue on, `finish_setup()` lets the device start. `virtio/driver_transport.hpp` lists what a transport
must have.

## Offering a device over PCI

`virtio_pci_device` puts any device function behind the PCI interface a guest's own drivers expect:

```cpp
structo::virtio::virtio_mmio_device<guest_phys_space, mem_t, net_t> device(mem, net);
structo::virtio::virtio_pci_device pci_device(device, structo::virtio::pci_identity{0x02'00'00});
```

Pass the guest's configuration space accesses to `config_read`/`config_write` and those to `bar_address()` to
`bar_read`/`bar_write`. After each, and after `try_kick()`, inject every message from `take_message()`.
