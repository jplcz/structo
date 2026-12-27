<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# NVMe (`hw/nvme.hpp`)

`hw::nvme_controller<Env>` drives an NVM Express controller, and each namespace it opens is a disk for
[`block_device_ref`](block_device_ref.md), so partition tables, file systems and the block cache work on it.

```cpp
struct env {
  std::uint64_t now_ms() const noexcept { return clock.milliseconds(); }
  void barrier() const noexcept { asm volatile("dsb sy" ::: "memory"); } // x86: mfence
  void relax() const noexcept { asm volatile("yield"); }
};

fn.set_command(structo::pci::command::bus_master);            // see pci.md for finding the device and its BAR 0
structo::hw::nvme_controller<env> nvme(bar0_regs, dma, my_env); // dma: at least dma_bytes(), coherent
RELOCO_RETURN_IF_ERROR(nvme.start());
RELOCO_ASSIGN_OR_RETURN(auto disk, nvme.open_namespace(1));
structo::hw::block_device_ref ref(disk);
```

It is meant for boot loaders and small kernels: one I/O queue, one command at a time, and every call waits for its
result. Data goes through a 128 KiB bounce buffer, so any memory can be read into.

- To sleep in place of polling, give `nvme_options::io_vector` an MSI-X vector and let `Env::relax()` wait for it.
- Writes are durable after `try_flush()`. Call `stop()` before power-off or before giving the controller to an OS.
- After `error::timed_out` or a fatal controller error, every call fails until `start()` resets the controller.
- Nothing is locked: use a controller and its namespaces from one thread at a time.
- Not supported: metadata formats, blocks above 4 KiB, several queues, namespace management.
