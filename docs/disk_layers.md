<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Layers above a disk

Each of these takes a [`block_device_ref`](block_device_ref.md) and is one again, so they can be stacked, with a
[partition](partition_table.md) below or a file system above. They use the formats of Linux.

## Checked reads (`hw/verity_disk.hpp`)

`hw::verity_disk` checks everything it reads against one hash, as dm-verity does. It is for system partitions, which
nobody may change: only the hash has to be protected, for example by the signature of the boot image.

```cpp
structo::hw::verity_area image(system_partition);
structo::hw::verity_area tree(hash_partition, 4096);                // where the tree begins, in bytes
structo::hw::verity_disk disk(shape, root, memory, image, tree);    // memory: shape.reader_memory(blocks)
auto fs = structo::fs::squashfs_filesystem::try_mount(structo::hw::block_device_ref(disk), ...);
```

- A read of something that was changed fails with `error::security_violation`.
- `veritysetup format` makes the tree, or `reloco::merkle_writer` on the device, with `write_verity_superblock`.
- `verity_superblock::try_parse` reads the sizes and the salt from the superblock. Anybody can change that. With a
  trusted root they can only make the disk look shorter or show blocks of the tree; compare `image_size` if that
  matters.
- Image and tree need blocks of the same size.

> **Warning:** without a crypto library (`RELOCO_CRYPTO_*`), reloco's own SHA-256 does this. It is **not meant for
> security**. Choose a proper library.

## Encryption (`hw/crypt_disk.hpp`)

`hw::crypt_disk` encrypts what is written to the disk below, as dm-crypt does with `aes-xts-plain64`.

```cpp
reloco::aes_256_xts cipher(key);                              // reloco/xts.hpp: needs a crypto library
structo::hw::crypt_disk disk(cipher, partition, memory);      // memory: 4096 bytes, or more to be faster
```

- `crypt_options` has the sector size, the number of the first sector (`iv_offset`) and `iv_large_sectors`.
- The key comes from you: from a [TPM](tpm.md), from fuses, or from a password with `reloco/password.hpp`. LUKS headers
  are not read.
- It keeps data secret from who gets the disk, but does not notice changes. For what is only read, put a `verity_disk`
  above it.

## Several disks as one (`hw/raid_disk.hpp`, `hw/raid_md.hpp`)

RAID 0, 1 and 5, in the format of Linux's md. `try_open_md` finds the members among the disks and keeps on them which
are up to date. `mdadm` can use such an array too, and `mdadm --create` makes them, as `try_make_md` does.

```cpp
const reloco::array<structo::hw::block_device_ref, 3> disks{a, b, c};   // in any order, others among them
reloco::array<structo::hw::raid_member, 3> members;
auto raid = structo::hw::try_open_md(disks, members, memory);           // 4 KiB, and for example 64 KiB for the data
if (raid && raid->needs_scrub()) {                                      // the last time it was not closed
  structo::hw::raid_scrub scrub;
  while (raid->scrub_some(scrub).value_or(false)) {}
}
const structo::hw::block_device_ref disk = raid->as_block_device();
...
auto ok = raid->close();                                                // so that nobody has to scrub
```

- **A disk fails:** what cannot be read comes from the others, and is written to the disk again. A disk that cannot
  write is left out from then on. `is_degraded` and `member_state` tell.
- **A new disk:** `replace`, and then `rebuild_some` until it returns `false`. Each call does a part, so the array can be
  used in between. After a restart it goes on where it was at the last `close`.
- **A crash or loss of power:** copies or parity may differ after that, and `needs_scrub` is true. Scrub before anything
  else. If a RAID 5 also lacks a disk, `try_open_md` fails, because some data may be wrong; `md_options::force` opens it
  anyway.
- **Looking after it:** `scrub_some` with `repair = false` only counts what differs. Doing that now and then finds bad
  places while the other disks still have the data.
- **Not supported:** RAID 6 and 10, disks of different sizes in a RAID 0, arrays that are being reshaped or have a
  journal or lists of bad blocks. A new disk for an array with a bitmap has to be added by Linux.

`raid_disk` alone, with `no_raid_metadata`, is for arrays whose state is kept elsewhere.
