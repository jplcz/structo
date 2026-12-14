<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Compressed boot payloads (`boot/decompress.hpp`)

Kernels, initramfs images and U-Boot/FIT payloads usually arrive compressed.
`structo/boot/decompress.hpp` recognises the format from the magic bytes,
and decompresses gzip, zlib and LZ4 into a buffer you provide. The decoders
are reloco's `inflate.hpp` and `lz4.hpp`.

```cpp
static reloco::inflate_workspace work; // about 3.3 KiB, for gzip and zlib

const auto format = structo::boot::detect_payload_format(initrd);
if (!structo::boot::payload_format_supported(format))
  panic("initramfs compressed with %s", structo::boot::payload_format_name(format).data());
const auto size = structo::boot::uncompressed_size_hint(initrd, format); // may be empty
// ... reserve *size bytes, or a configured maximum ...
auto r = structo::boot::decompress_payload(initrd, out, work);
if (!r)
  panic("initramfs: corrupt or too large");
unpack_cpio(out.first(r->produced));
```

## Formats

| `payload_format` | Magic | Decompressed |
|---|---|---|
| `gzip` | `1f 8b 08` | yes: CRC-32 and length checked |
| `zlib` | valid CMF/FLG, method 8 | yes: Adler-32 checked |
| `lz4_frame` | `04 22 4d 18` (`lz4`, U-Boot) | yes: XXH32 checksums when present |
| `lz4_legacy` | `02 21 4c 18` (`lz4 -l`, Linux) | yes |
| `xz`, `lzma`, `bzip2`, `lzo`, `zstd` | their usual magics | recognised only: `error::unsupported_operation` |
| `unknown` | anything else | `error::bad_message` |

## Concatenated members

An initramfs can be several compressed archives one after another, with
zero padding between them (Linux reads them all). `decompress_payload`
does the same: after each member it skips zero bytes, and continues if
another member of the same format follows. Anything else ends the payload
and is left unconsumed:

- `decompress_result::consumed` says where the payload ended;
- `members` counts the members decoded;
- padding at the very end is consumed.

A corrupt later member is an error, not the end of the payload.

## Size hints

`uncompressed_size_hint(blob, format)` returns the size the payload
declares, when it declares one:

- **gzip:** the trailer's length field, modulo 4 GiB, which is exact for a
  single member.
- **LZ4 frame:** the content size, if the frame records it.
- **LZ4 legacy:** the 32-bit size Linux appends to a compressed kernel.

It is only a hint for sizing the buffer; decompression still checks
bounds. zlib records no size.

## U-Boot and FIT

- `uboot::decompress_image(image, out, work)` decompresses a verified
  legacy uImage according to its `ih_comp`, and copies uncompressed images.
  A payload whose magic does not match the header is `error::bad_message`.
- `uboot::payload_format_of(compression)` maps `ih_comp` to a
  `payload_format`; U-Boot's `lz4` is the frame format.
- `uboot::fit_payload_format(name)` maps a FIT image node's `compression`
  property.

## Errors and limits

- **Errors:** corrupt input and checksum mismatches are
  `error::bad_message`; an output buffer that is too small is
  `error::capacity_exceeded`.
- **Output buffer:** must hold the whole result, because the decoders copy
  back-references from it.
- **Memory:** nothing allocates, and the stack use is small. The only large
  working memory is the caller's `reloco::inflate_workspace`.
