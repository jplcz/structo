<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Design: files in an RPMB (`fs/rpmb_files.hpp`)

Status: built: `fs/rpmb_files.hpp`, see [rpmb_files.md](../rpmb_files.md).

Flat names, no directories. 128 KiB to some tens of MiB. Every change is atomic, nobody without the key can change or
roll back anything, and contents and names are encrypted. No allocation: the caller gives the memory.

## What the hardware gives, and what follows from it

| RPMB | What we do with it |
|---|---|
| Blocks of 256 bytes, each written whole or not at all | One block is one file record. A change is done when its record is written: no journal |
| Every answer is signed and has our nonce | No hash tree, no checksums, no versions against rollback: what is read is what is there now |
| Every write raises a counter that never goes back | It gives the numbers for encryption that must never repeat, and the order of records after a crash |
| A write costs 3 to 5 transfers, whatever its size up to a limit | Write few, large pieces; put small files into the record itself |
| 2^32 writes, then read-only for ever | Count writes, not bytes. At 1 write per second that is 136 years |
| The device levels its own wear | Records are overwritten in place. No log, no garbage collection |
| Anybody can read it | Everything but the numbers for the cipher is encrypted |
| Addresses have 16 bits: 16 MiB | More than that is several regions (UFS) |

How much can be written at once differs: 1 block always; 32 (8 KiB) if an eMMC 5.1 says so (`EXT_CSD[166]` bit 4);
`bRPMB_ReadWriteSize` for UFS. **Correctness needs 1 only**; more is speed. Some eMMCs report `[222]` wrongly, so only
bit 4 counts, and the 2 blocks that older ones may have are not used. Some controllers fail with more than one block,
which may show at any time after mounting: `most_written()` is asked before each write, and nothing that one write has
is taken for written together.

## Structure

```
region 0:  | volume | record 0 | record 1 | ... | record S-1 | data ... |
region 1:  | volume | data ...                                          |      (UFS only, up to region 3)

record "wifi.key" (40 bytes)        record "log" (70,000 bytes)
+--------------------------+        +--------------------------+
| id, size, name           |        | id, size, name           |
| the 40 bytes themselves  |        | extent: blocks 900..1023 | --> 124 data blocks
+--------------------------+        | extent: blocks 40..189   | --> 150 data blocks
                                    +--------------------------+
```

- A volume has a part of each region, its *range*: whole blocks of 256 bytes, the first of which is a **volume block**.
- The **record table** follows in region 0. Its size `S` is chosen when formatting and is the most files there can be,
  less the free records that a change of several files needs. A record does not move while its file lives, unless such
  a change moves it.
- All else is **data**. Which blocks are free is not stored: those that no valid record names.

## Format, version 1

All numbers have their lowest byte first. Bytes that are not mentioned, and reserved ones, are written as 0 and have to
be 0.

**Block numbers** have 24 bits: the region in bits 16 to 23, and the block in the range of that region in bits 0 to 15.

### Volume block

Block 0 of every range. Nothing in it is secret, and it is not encrypted.

| At | Size | Field | |
|---|---|---|---|
| 0 | 8 | `magic` | `"STRPMBF1"` |
| 8 | 2 | `version` | 1. Another one is refused |
| 10 | 1 | `region` | The region that this block is in; a wrong one is refused |
| 11 | 1 | `regions` | How many there are, 1 to 4 |
| 12 | 2 | `records` | `S` |
| 14 | 2 | reserved | |
| 16 | 4 | `epoch` | The write counter of region 0 that was used for the block when the volume was last mounted |
| 20 | 4 | `completed` | The last change of several files that is complete; 0: none yet |
| 24 | 32 | `ranges` | 4 times: first block in the region (4), and how many (4); 0 and 0 if there is no such region |
| 56 | 16 | `id` | Random, made when formatting. The salt from which the key for encryption is derived |
| 72 | 8 | `key_check` | 8 zeros, encrypted with the nonce 0 (4), 0xFFFFFFFF (4), 0 (4), which no block has: tells a wrong key from a damaged volume |

Only the block of region 0 counts for `epoch` and `completed`. The others have the same values from mounting, and are
written for the sake of their region's counter.

### Record

| At | Size | Field | |
|---|---|---|---|
| 0 | 4 | `epoch` | **In the clear**, as all up to here is needed to decrypt the rest |
| 4 | 3 | `number` | The write number. `epoch` and `number` together are the **order**: no two are the same |
| 7 | 1 | `kind` | 0: free, and the rest is 0. 1: a file. 2: a file was removed (only in a change of several files) |
| 8 | 4 | `file` | **Encrypted from here on.** The number of the file, from 1 on. It stays when the file is renamed |
| 12 | 4 | `size` | In bytes |
| 16 | 4 | `change` | The change of several files that this belongs to; 0: it was written alone |
| 20 | 4 | `ends` | The file that this one has replaced by renaming; 0: none |
| 24 | 1 | `name_size` | 1 to 64. 0 for kind 2 |
| 25 | 1 | `extents` | How many follow the name |
| 26 | 1 | `form` | 0: the content follows the name. 1: extents follow it. 2: one extent, whose blocks are the list of extents |
| 27 | 1 | reserved | |
| 28 | `name_size` | `name` | Any bytes, compared as they are |
| | `size`, or 12 for each extent | | The content, or the extents |

So 228 bytes are shared by the name and what follows. With a name of 16 bytes: 212 bytes of content, or 17 extents. With
one of 64: 164 bytes, or 13 extents.

### Extent

Blocks that follow each other, in one region, written in one go and in order.

| At | Size | Field | |
|---|---|---|---|
| 0 | 3 | `block` | The first one |
| 3 | 3 | `number` | The write number of the first one; each block after it has one more |
| 6 | 2 | `count` | How many, less 1 |
| 8 | 4 | `epoch` | |

Extents are in the order of the content. All blocks but the last one of a file are full; what is behind its end means
nothing, and does not come back when the file grows. Two extents become one if both `block` and `number` go on and the
`epoch` is the same.

**List of extents** (form 2): 21 extents in each block, then the `file` number (4 bytes). It has at most 32 blocks,
which is 672 extents, and is written anew with each change, to another place. If a file would need more, or more than
the memory has room for, it is written anew as a whole, which makes it few extents again.

### Encryption

Each block that is written, data, list or record, takes the next write number. The cipher gets a nonce of 12 bytes,
`epoch` (4), `number` (4), 0 (4). Any cipher that makes a stream from that will do, such as AES-256-CTR and ChaCha20.
Numbers begin with 1 in each epoch. Of a record,
bytes 8 to 255 are encrypted; of other blocks, all. After 2^24 numbers the volume block is written with a new `epoch`.

## Which record counts

1. A record with `change` greater than `completed` belongs to a change that was not finished. It does not count.
2. Of several records with the same `file`, the one with the greatest order counts.
3. A record does not count if one that does has its file as `ends`, or is of kind 2 for that file, and has a greater
   order.

The others are *stale*. Two rules keep them from coming back to life:

- **A record that makes another one stale is changed only after the stale one was overwritten.**
- **Records of an unfinished change are overwritten before the next change of several files begins.** Otherwise they
  would count as soon as that one is complete.

A model of these rules (random changes, with the power cut before any write, while mounting too) went through 113,548
cuts, and each file was old or new every time. Without either of the two rules it finds lost or revived files at once.

## Steps

**Mount**: read the volume blocks, and check them. Write each with the counter of region 0 as the new `epoch`, until all
counters have moved. Read the record table, in the largest pieces that the device can. Find which records count. Check
that no two files have one name, and that no block is used twice or is outside of its range: else `bad_message`, and
nothing is changed. Mark the used blocks in the bitmap.

**Put, alone**: content that fits goes into the record. Else write the data to free blocks, then the record: in its
place, or in a free one for a new file. The blocks that it had are free once the record is confirmed.

**Rename over another file**: the record gets the new name, and `ends` the number of the other file, in one write.
The other record is stale, and overwritten later.

**Remove, alone**: overwrite what the record makes stale, then the record with zeros.

**Several files**: write their data; write their records to free places, with `change` = `completed` + 1, and kind 2 for
those that are removed; write the volume block with `completed` raised by 1. This last write makes all of it valid.

**Format**: zeros into the record table, then the volume blocks, that of region 0 last.

## What changes cost

`A`: blocks in one atomic write (1 or 32). Counted in signed writes:

| Change | Writes |
|---|---|
| Create, replace or change a file that fits into its record | 1 |
| Write `n` blocks of data, then the record | about `n / A` + 1 |
| Change some bytes in a large file | the pieces they are in, to new places, + 1 |
| Delete, rename | 1 |
| Rename over another file | 1: the record says which file it ends |
| Several files at once | their data, 1 for each record, + 1 that makes them valid |
| Mount for writing | 1 for each region |

1 MiB is 129 writes with `A` = 32, and 4097 with `A` = 1.

A change that meets a stale or unfinished record has one more write for each of those. That happens after renaming over
a file, after several files at once, and after a crash.

## Security

**Held-back writes (CVE-2020-13799).** The answer to a *failed* write has no nonce. Who sits on the bus can keep a
signed write, answer "failed" or cut the power, and let it through later, as long as the counter has not moved. So:

1. **Mounting begins with a write** of the volume block in each region, until its counter is seen to have moved.
   Every write from before is dead then. Only after that are the records read.
2. A write whose end is not known is sent again, **the very same frames**: never two different writes with one counter,
   or the attacker could choose. If the counter still does not move, a volume block is written, and then the block is
   read: it is the old one or the new one for good. Until one of both succeeds, the volume takes no changes.
3. Nothing is reported as done before its answer with the next counter value has come.

`hw::rpmb` today says "read the block" after such an error. That is not enough, and is to be corrected with this.

**Encryption.** A stream cipher must never use a number twice. Taking the write counter itself would do that: a write
that was lost is followed by another one with the same counter, and the bus has seen both. Instead, the volume block of
each mount stores the counter as `epoch`, and has no secrets in it; every block after that gets (`epoch`, a write number
in memory that only goes up). A lost write has used up its number as well, and no random numbers have to be kept.

**Integrity** is that of the RPMB key: whoever has it can change files. The key for encryption is another one; both are
derived from a secret of the device. The cipher comes from the caller (`Env`), as the MAC does today: built-in code is
never chosen silently.

**Several regions**: the frames do not say which region they are for, so an attacker could send a request to another
one. Each region must have its own key. Records stay in region 0, data can be anywhere.

**Not hidden**: how many files there are, about how large, and when they change. **Not prevented**: destroying the
device. **Not promised**: that deleted data are gone from the flash inside; they stay encrypted.

## Use

```cpp
struct my_env {  // as for hw::rpmb, and:
  reloco::result<void> crypt(const nonce &n, reloco::span<std::byte> data) const noexcept; // AES-256-CTR, ChaCha20
};
auto files = fs::rpmb_files<Rpmb, my_env>::mount(rpmb, env, memory);     // needs memory_for(blocks, records)

files->put("wifi.key", key);                           // replaces all of it, at once
files->get("wifi.key", out);                           // how many bytes it has
files->write("log", offset, bytes);                    // one change
files->rename("new", "old");   files->remove("old");
auto t = files->begin();  t.put("a", x);  t.put("b", y);  t.commit();    // both, or none
files->writes_left();
```

Other parts keep their own blocks (`boot::rpmb_rollback_counter`): the volume gets a range. Their writes move the
counter too, which `busy` tells; it is read again then.

Memory: 1 bit for each block and 16 bytes for each record. 16 MiB with 1024 files: 8 + 16 KiB, and 8 KiB to read and
write in one piece (256 bytes also work).

## Order of work

1. `hw::rpmb`: several blocks in one request (one MAC for all), the counter kept between writes, and the rule for
   held-back writes. `mmc_card` tells how many blocks are atomic. This helps today's users as well.
2. `fs/rpmb_files.hpp`: format, mount, whole files, parts of files, transactions.
3. `filesystem_ref` on top, and UFS regions.

Tests: the RPMB simulator with power cut at **every** frame, and after each cut all files are old or new; an attacker
who holds back, repeats, swaps and drops frames; no number for the cipher twice, in all runs; random changes against a
simple model; a fuzzer for damaged volumes; arm32, arm64, riscv32, riscv64, x86 and x86-64.

## Compared with OP-TEE

Its RPMB file system also writes data first and the table last. It differs in: no content in the table entry, so a small
file takes at least two writes; a key for each file; no change of several files at once.

## To be checked before building

JESD84-B51 and JESD220 themselves for the atomic sizes: what is above comes from drivers and articles about them.

Sources: [Linux patch on EXT_CSD 166 and
222](https://gitlab.e.foundation/e/devices/android_kernel_fairphone_FP3/-/commit/e3661924f362bbbb56767eda8330c22e69f016fa),
[16 MiB for each UFS region](https://lkml.iu.edu/2601.3/08185.html), [keys of UFS
regions](https://www.synopsys.com/blogs/chip-design/advanced-rpmb-ufs4-authentication.html), [CERT
VU#231329](https://kb.cert.org/vuls/id/231329), [OP-TEE secure
storage](https://optee.readthedocs.io/en/4.9.0/architecture/secure_storage.html).