<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# SD cards and eMMC (`hw/mmc_card.hpp`, `hw/sdhci.hpp`)

`hw::mmc_card` makes an SD card or an eMMC a disk, a `block_device_ref`, for the partition table, FAT and the
[boot loader](ab_boot.md). `hw::sdhci` drives the standard host controller, which PCs and most SoCs have.

```cpp
hw::sdhci<my_env> host(regs, env, dma);                    // dma: a dma_region of dma_bytes(), below 4 GiB
RELOCO_RETURN_IF_ERROR(host.start());
reloco::array<std::byte, 512> work;                        // only for try_open()
RELOCO_ASSIGN_OR_RETURN(auto card, (hw::mmc_card<hw::sdhci<my_env>, my_env>::try_open(host, env, work)));

hw::block_device_ref disk(card);
RELOCO_RETURN_IF_ERROR(disk.try_read_blocks(0, buffer));
```

- Without a `dma_region`, the CPU copies the data through a register. That is slower, but needs no coherent memory.
- All calls are polled, and one thread at a time may use a card, with all its partitions.
- `try_open()` finds the number of data lines and the speed: up to 50 MHz for SD cards, 52 MHz for eMMC.
- A write returns when the data is in the flash. An eMMC's cache stays off.
- Some controllers fail with more than one block in a command: set `sdhci_options::max_blocks` to 1. RPMB then uses one
  block at a time, too. Its commands are still those for several blocks (CMD23 with 18 or 25), as eMMCs have no others
  for it.
- After a card was changed, call `host.start()` and `try_open()` again. `card_present()` tells whether one is there.

## Partitions of an eMMC

```cpp
auto boot = card.boot_partition(0);                        // or 1: a disk of its own
auto port = card.rpmb_port();                              // the Transport of hw::rpmb
hw::rpmb<decltype(port), my_keys> store(port, keys);
```

`info()` tells their sizes. With `boot::rpmb_rollback_counter`, the RPMB keeps the boot loader's rollback counter; see
[A/B boot](ab_boot.md) for the key and its protection. [`fs::rpmb_files`](rpmb_files.md) keeps files there.

## Other controllers

A class with the functions listed in `hw/mmc_host.hpp` takes the place of `hw::sdhci`.

## Not supported

- UHS-I, HS200 and HS400, which need 1.8 V signalling and tuning
- SDIO, locked cards, erasing, SD cards of more than 2 TB, and MMC cards older than version 4
- SoCs whose SDHCI needs its own setup of clocks and delays beyond `sdhci_options`

## Tested

[`examples/baremetal_qemu_virt_sdhci`](../examples/baremetal_qemu_virt_sdhci) uses two SD cards and an eMMC on QEMU, on
AArch64, 32-bit Arm, RV64, RV32, x86-64 and i386. QEMU's controller has 4 lines, so 8 lines ran in unit tests only.
Nothing ran on hardware.
