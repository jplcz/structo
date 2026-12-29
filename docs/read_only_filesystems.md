# Read-only filesystems: squashfs, EROFS, cpio and ISO 9660

A system that updates itself with two slots ([`ab_boot`](ab_boot.md)) usually has a root filesystem that nobody writes: squashfs or EROFS. Linux's initramfs is a cpio archive, and installation disks and images for virtual machines are ISO 9660. These readers show all of them as a [`filesystem_ref`](filesystem_ref.md). They allocate nothing.

| Header | What it reads | Made by |
|---|---|---|
| `structo/fs/squashfs.hpp` | squashfs 4.0 on a `block_device_ref` | `mksquashfs` |
| `structo/fs/erofs.hpp` | EROFS on a `block_device_ref` | `mkfs.erofs` |
| `structo/fs/cpio.hpp` | a cpio archive ("newc") in memory | `cpio -H newc`, `dracut`, `mkinitcpio` |
| `structo/fs/iso9660.hpp` | ISO 9660, with Rock Ridge or Joliet, on a `block_device_ref` | `xorriso`, `genisoimage`, `mkisofs` |

```cpp
using structo::fs::block_codec;
static structo::fs::block_decompressor<block_codec::zstd> unpack;  // only what the image was made with
static reloco::array<std::byte, 512> block;                        // a block of the disk
static reloco::array<std::byte, 128 * 1024> packed;
static reloco::array<std::byte, 136 * 1024> plain;

auto part = table->try_open_partition(*slot);                      // see partition_table.md
structo::fs::squashfs_filesystem root(part->as_block_device(), {block, packed, plain}, unpack);
if (auto ok = root.mount(); !ok) {
  // invalid_argument: no squashfs, or cut off. unsupported_operation: a compressor that is not in `unpack`.
  // capacity_exceeded: root.needs() has the sizes that this image needs.
}
structo::fs::filesystem_ref fs(root);
auto n = fs.try_read_file("/boot/vmlinuz", kernel);
```

## Memory

`block_decompressor<Codecs...>` has tables only for the formats that it is given, and the code of the others is not built in:

| `block_codec` | squashfs `-comp` | EROFS `-z` | Tables |
|---|---|---|---|
| `zlib` | `gzip` | | 3.3 KiB |
| `deflate` | | `deflate` | the same |
| `lz4` | `lz4` | `lz4`, `lz4hc` | none |
| `xz` | `xz` | | 28 KiB |
| `lzma` | | `lzma` | the same |
| `zstd` | `zstd` | `zstd` | 10 KiB |

Anything else that can be called as a `decompress_ref` does as well, such as a hardware decompressor.

The buffers of a `compressed_room`:

| | squashfs | EROFS |
|---|---|---|
| `block` | a block of the disk | a block of the disk |
| `packed` | `-b` (128 KiB unless given) | `-C`, or a block of the filesystem, and `erofs_packed_extra` |
| `plain` | `-b` and 8 KiB | `--max-extent-bytes` |

`mksquashfs -b 16K` and `mkfs.erofs -C16384 --max-extent-bytes=65536` make images that need little. Give `--max-extent-bytes` with `-Efragments` above all: the ends of all files are one file there, which has large pieces. An EROFS image that is not compressed needs only `block`.

A piece that is read whole is unpacked straight into the buffer of the caller, so large reads are the fastest. For smaller reads the last piece stays in `plain`: reading a file from its start to its end unpacks each piece once.

Opening or reading a file takes some 2 KiB of stack, beside what the decompressor needs.

## cpio

```cpp
const auto count = structo::fs::cpio_filesystem::count_nodes(archive); // about one for each entry
// `nodes`: a span of *count cpio_node, from an allocator
structo::fs::cpio_filesystem initramfs(archive, nodes);
auto ok = initramfs.mount();                      // capacity_exceeded: too few nodes
auto init = initramfs.view("/sbin/init");         // the file, where it is in the archive
```

The archive is unpacked first: see [`boot/decompress.hpp`](decompress.md). As in Linux, several archives in a row are one, a later file takes the place of an earlier one with the same name, entries behind a link to a directory go to that directory, and hard links are the same file. Directories that the archive does not mention are made. A name with `..` is refused.

## ISO 9660

```cpp
static reloco::array<std::byte, 2048> block;             // a block of the drive; of an image on a disk 512 do
structo::fs::iso9660_filesystem cd(drive, block);
auto ok = cd.mount();                                    // then cd.label(), cd.names()
structo::fs::filesystem_ref fs(cd);
auto n = fs.try_read_file("/boot/vmlinuz", kernel);

for (std::size_t i = 0;; ++i) {                          // what a BIOS or UEFI may start (El Torito)
  auto image = cd.boot_image(i);
  if (!image || !image->has_value()) break;
  // (*image)->platform, media, load_segment, load_bytes, and offset: where it is on the disk
}
```

The names are those of Rock Ridge, else of Joliet, else the plain ones in lower case and without their version, as Linux shows them. For UEFI, the image at `offset` is a FAT filesystem that has `/EFI/BOOT/BOOTX64.EFI`: see `structo/fs/fat.hpp`. For a BIOS it is code, of which `load_bytes` go to `load_segment * 16`, or to 0x7C00 if that is 0.

## Notes

- Writing gives `permission_denied`. At most 8 files and directories are open at once; further ones give `busy`.
- Symbolic links are followed, at most 16 for a path, each at most 1024 bytes with what is left of the ones before. A loop gives `invalid_argument`. Directories in a path are at most 32 deep.
- Owners, permissions, times and extended attributes are not shown. Devices, pipes and sockets are `file_type::other`.
- squashfs: all of version 4.0 but the compressors LZO and LZMA.
- EROFS: `-Eztailpacking`, `-Efragments`, `-Eall-fragments`, `--chunksize`, `-Ededupe` (with LZMA only what is used whole) and compressed directories. Not images with several devices, a separate or compressed area for metadata (`-m`), addresses of 48 bits, or LZ4 as in Linux before 5.4: these give `unsupported_operation`.
- ISO 9660: files may have several parts, so be larger than 4 GiB. Not files that are interleaved or packed with zisofs (`unsupported_operation`), sessions after the first, or UDF, which most Windows installation disks need.
- Damage gives an error and never leaves the buffers, but nothing here notices that data was changed. Check a signature over the image before it is used, or each block while it is read (reloco's `merkle_tree.hpp`, as dm-verity does).
