<!--
SPDX-FileCopyrightText: 2027 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Files in an RPMB (`fs/rpmb_files.hpp`)

eMMC and UFS devices have a small memory (128 KiB to 16 MiB, more with UFS) that only accepts signed writes, each once:
the RPMB. `fs::rpmb_files` keeps files there. Who has the device in their hands cannot read them, change them, or bring
back an older state. Typical contents are keys, certificates, settings, and counters.

```cpp
auto port = card.rpmb_port();                                      // hw/mmc_card.hpp
hw::rpmb<decltype(port), my_keys> rpmb(port, keys);                // hw/rpmb.hpp: has the key of the RPMB
fs::rpmb_aead_cipher<reloco::aes_256_gcm> cipher(secret);          // has another one
static fs::rpmb_files_memory<16384, 256> memory;                   // for 4 MiB and 256 files

fs::rpmb_files files(fs::rpmb_volume<decltype(rpmb)>(rpmb, {0, 16384}), cipher, memory.space());
auto ok = files.mount();
if (!ok && ok.error() == reloco::error::not_found)
  ok = files.format(random_id, 256);                               // 16 random bytes; up to 256 files

RELOCO_RETURN_IF_ERROR(files.put("wifi.key", key));                // the whole file
RELOCO_ASSIGN_OR_RETURN(const std::size_t size, files.get("wifi.key", out));
RELOCO_RETURN_IF_ERROR(files.write("log", 1000, line));            // a part of it
RELOCO_RETURN_IF_ERROR(files.rename("new", "old"));
RELOCO_RETURN_IF_ERROR(files.remove("old"));
```

- **Each call is one change**: done when it returns without an error, and after a loss of power either done or not.
- Names have 1 to 64 bytes. There are no directories.
- One thread at a time. No memory is allocated.

## Several files at once

```cpp
RELOCO_ASSIGN_OR_RETURN(auto change, files.begin());
RELOCO_RETURN_IF_ERROR(change.put("user", user));
RELOCO_RETURN_IF_ERROR(change.put("password", password));
RELOCO_RETURN_IF_ERROR(change.remove("token"));
RELOCO_RETURN_IF_ERROR(change.commit());                           // all of it, or nothing
```

Each file of the change needs a free record until the next change, so format with room for more files than you have.
`change.files()` reads the files as they were before. Without `commit()`, nothing is changed.

## The keys

| Key | Who needs it | Who has it must be unable to tell it |
|---|---|---|
| of the RPMB, programmed once | `hw::rpmb`, to write and to check what it reads | or they can change everything |
| of the files, derived from a secret by `rpmb_aead_cipher` | `rpmb_files`, to encrypt | or they can read everything |

Keep both where only the boot loader or a secure world can read them, such as in fuses or a key unit. Your own class can
take the place of `rpmb_aead_cipher`, so that the key never leaves that unit; the top of the header says what it needs.

> **Warning:** without a crypto library (`RELOCO_CRYPTO_*`), reloco's own code does the cryptography. It is not meant
> for security; see [crypto](crypto.md).

An attacker can still destroy the files, and sees how many there are, about how large they are, and when they change.
Removed data stays in the flash, but encrypted.

## What it costs

| Change | Writes |
|---|---|
| A file that fits into 228 bytes together with its name | 1 |
| A larger one | 1 for each piece, and 1 |
| Renaming, removing | 1, or 2 |
| Several files | as above for each, and 1 |
| Mounting | 1 for each region |

A piece is 8 KiB if the eMMC and its controller can write that at once, else 256 bytes. `NumBlocks / 8` + 16 bytes for
each file + 1.5 KiB + 768 bytes for each block of a piece is the memory. The device takes 2^32 writes; `writes_left()`
tells how many are left. After that, the files can still be read.

Parts of a large file that are changed go to new places. A file in more parts than the memory for the list has (21 for
each `Lists` of `rpmb_files_memory`) is written anew as a whole, which needs room for a second copy.

## With other things in the same RPMB

Give the volume a range that leaves their blocks out. `boot::rpmb_rollback_counter` has one block:

```cpp
boot::rpmb_rollback_counter<decltype(rpmb)> counter(rpmb, 0);
fs::rpmb_volume<decltype(rpmb)> volume(rpmb, {1, blocks - 1});
```

A UFS device has up to four regions, each with a key of its own; `volume.add(other, range)` makes them one volume.

## As a filesystem

```cpp
fs::rpmb_filesystem backend(files);                                // fs/rpmb_filesystem.hpp
fs::filesystem_ref ref(backend);                                   // see filesystem_ref.md
```

## Tested

Loss of power before and just after every kind of write, 2,400 times in random changes; an attacker who keeps writes
back, lets them through later, and repeats or changes answers; volumes with damaged records, also by a fuzzer.
[`examples/baremetal_qemu_virt_sdhci`](../examples/baremetal_qemu_virt_sdhci) keeps files in the RPMB of QEMU's eMMC on
AArch64, 32-bit Arm, RV64, RV32, x86-64 and i386. Nothing ran on hardware, and nothing on UFS.

The format, and why it is so, is in [design/rpmb_files.md](design/rpmb_files.md).
