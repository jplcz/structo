# Raw NAND flash as a disk (`hw/nand_disk.hpp`)

NAND flash without a controller of its own has bad blocks, bits that flip, and blocks that wear out. `hw::nand_disk` makes it a [`block_device_ref`](block_device_ref.md), so that the filesystems and everything else for disks work on it. It allocates nothing.

(eMMC, SD cards and NVMe do all this inside. For them see [`mmc.md`](mmc.md) and `hw/nvme.hpp`; for NOR flash, [`i2c_spi.md`](i2c_spi.md).)

```cpp
structo::hw::spi_device device(controller, {0, 0, 50'000'000});
RELOCO_ASSIGN_OR_RETURN(auto chip, structo::hw::spi_nand<my_env>::try_probe(structo::hw::spi_ref(device), env));

static reloco::array<std::byte, 3 * 2048> buffers;     // three pages
structo::hw::nand_disk disk(chip, buffers);
auto ok = disk.mount();
if (!ok && ok.error() == reloco::error::not_found)      // never used
  ok = disk.format();

structo::hw::block_device_ref dev(disk);               // blocks of one page
RELOCO_RETURN_IF_ERROR(dev.try_write_blocks(0, data));
RELOCO_RETURN_IF_ERROR(dev.try_flush());
```

## Which parts to use

| Chip | Driver | Error correction |
|---|---|---|
| SPI NAND | `hw/spi_nand.hpp` | in the chip |
| Parallel (ONFI, 8 bits) | `hw/onfi_nand.hpp` | `hw::nand_bch<Chip, Bits>`, in software: as many bits in 512 bytes as the data sheet demands |
| Behind a controller with its own correction | a class of yours | in the controller; `hw/nand.hpp` has the six functions that `nand_disk` needs |

Both drivers read the sizes from the chip.

## What to expect

- **Loss of power** at any moment: after `mount` the disk is as it was at some moment since the last `flush`. Writes are never reordered: if one is there, all before it are.
- **`flush` costs space until the next clean-up**: it ends a group of pages (16, with pages of 2 KiB), whatever it holds. Collect writes before it, with a [block cache](block_cache_ref.md) for example.
- **Wear**: writes go around the whole chip, so a block that is written all the time wears out no sooner than the others. Data that nobody changes moves along.
- **Bad blocks** from the factory are left alone, later ones are replaced and marked. One in 40 is planned for; `nand_disk_options::bad_blocks` changes that, and with it the size of the disk.
- **Wrong bits**: data with many of them is written anew with the next write to the disk. Data that nobody reads is not checked: read the whole disk now and then, every few months.
- **Lost data** gives `error::bad_message` for that block until it is written again. If the map of the disk is hit, writes fail with the same error once its place is needed: copy what can be read, then `format`.
- **Speed**: finding a block takes a few short reads. A write may have to empty some blocks first, so one can take some 100 ms while most take one page's time.
- **Memory**: three pages and about 700 bytes, whatever the size of the chip. `nand_bch` has another 800.

The format is its own. Linux's UBI, or the bad block tables of a boot ROM, are not understood; use a part of the chip for them, and give `nand_disk` a `Pages` class that shows only the rest.
