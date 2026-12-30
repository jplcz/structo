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
