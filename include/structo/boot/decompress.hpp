// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file decompress.hpp
 * @brief Compressed boot payloads: recognise the format of a kernel, initramfs or U-Boot/FIT image payload by its
 * magic bytes, and decompress gzip, zlib, LZ4 (frame or legacy) and zstd into a caller-provided buffer.
 *
 * - `detect_payload_format(blob)`: gzip, zlib, LZ4 frame, LZ4 legacy (what Linux's `CONFIG_*_LZ4` writes), xz, lzma,
 *   bzip2, lzop, zstd, or `unknown`. Only gzip, zlib, zstd and the LZ4 formats can be decompressed here
 *   (`payload_format_supported`); the others are recognised so callers can report them.
 * - `decompress_payload(blob, out, work)`: decompresses every concatenated member of the detected format, skipping
 *   zero padding between members, as Linux does for an initramfs built from several archives. Decoding stops before
 *   anything that is not another member (padding at the end is consumed); `consumed` says where.
 * - `uncompressed_size_hint(blob, format)`: the size the payload declares, if it does (gzip's trailer, the
 *   content size of an LZ4 or zstd frame, the size Linux appends to a compressed kernel), to size the output buffer.
 * - `uboot::decompress_image(image, out, work)` and `fit_payload_format(name)`: the same for a verified legacy
 *   uImage (by its `ih_comp`) and for a FIT image node's `compression` property.
 *
 * Decompression itself is reloco's `inflate.hpp`, `lz4.hpp` and `zstd.hpp`: the output must hold the whole result, the
 * `payload_workspace` (about 14 KiB) comes from the caller, and nothing allocates. Who has no zstd payloads can give a
 * `reloco::inflate_workspace` instead (about 3.3 KiB): zstd is then an unsupported format.
 * Corrupt data and checksum mismatches are `error::bad_message`, a too-small output is `error::capacity_exceeded`,
 * a recognised but unsupported format is `error::unsupported_operation`.
 *
 * @code
 * static structo::boot::payload_workspace work;
 * const auto format = structo::boot::detect_payload_format(initrd);
 * auto size = structo::boot::uncompressed_size_hint(initrd, format); // optional
 * // ... reserve *size bytes (or a configured maximum) for out ...
 * auto r = structo::boot::decompress_payload(initrd, out, work);
 * if (!r)
 *   panic("initramfs: %s", structo::boot::payload_format_name(format));
 * unpack_cpio(out.first(r->produced));
 * @endcode
 */

#include <cstddef>
#include <cstdint>
#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/inflate.hpp>
#include <reloco/lz4.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/zstd.hpp>
#include <structo/boot/uboot.hpp>

namespace structo::boot {

/** @brief Compression formats recognised by `detect_payload_format`. */
enum class payload_format : std::uint8_t {
  unknown,    ///< No known magic: possibly uncompressed.
  gzip,       ///< RFC 1952 (`1f 8b 08`).
  zlib,       ///< RFC 1950 (a valid CMF/FLG pair with method 8).
  lz4_frame,  ///< LZ4 frame format (`lz4`, U-Boot).
  lz4_legacy, ///< LZ4 legacy format (`lz4 -l`, Linux kernels and initramfs).
  xz,         ///< Recognised only.
  lzma,       ///< Recognised only (`lzma_alone`, as Linux writes it).
  bzip2,      ///< Recognised only.
  lzo,        ///< Recognised only (lzop).
  zstd,       ///< RFC 8878 (`28 b5 2f fd`; Linux kernels and initramfs); needs a `payload_workspace`.
};

/** @brief A short lowercase name ("gzip", "lz4-legacy", ...). */
[[nodiscard]] constexpr reloco::string_view payload_format_name(payload_format f) noexcept {
  switch (f) {
  case payload_format::gzip:
    return "gzip";
  case payload_format::zlib:
    return "zlib";
  case payload_format::lz4_frame:
    return "lz4";
  case payload_format::lz4_legacy:
    return "lz4-legacy";
  case payload_format::xz:
    return "xz";
  case payload_format::lzma:
    return "lzma";
  case payload_format::bzip2:
    return "bzip2";
  case payload_format::lzo:
    return "lzo";
  case payload_format::zstd:
    return "zstd";
  case payload_format::unknown:
    break;
  }
  return "unknown";
}

/** @brief Whether `decompress_payload` can decode @p f, with a `payload_workspace`. */
[[nodiscard]] constexpr bool payload_format_supported(payload_format f) noexcept {
  return f == payload_format::gzip || f == payload_format::zlib || f == payload_format::lz4_frame ||
         f == payload_format::lz4_legacy || f == payload_format::zstd;
}

/** @brief Working memory for `decompress_payload`, of every format. About 14 KiB: make it a static or a member. */
struct payload_workspace {
  reloco::inflate_workspace inflate{};
  reloco::zstd_decoder zstd{};
};

namespace detail {

template <std::size_t N>
bool payload_starts_with(reloco::span<const std::byte> blob, const reloco::array<std::uint8_t, N> &magic) noexcept {
  if (blob.size() < magic.size()) {
    return false;
  }
  std::size_t i = 0;
  for (const std::uint8_t b : magic) {
    if (static_cast<std::uint8_t>(blob[i++]) != b) {
      return false;
    }
  }
  return true;
}

inline std::uint32_t payload_le32(reloco::span<const std::byte> blob, std::size_t at) noexcept {
  std::uint32_t v = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    v |= static_cast<std::uint32_t>(static_cast<std::uint32_t>(blob[at + i]) << (8U * i));
  }
  return v;
}

} // namespace detail

/** @brief The compression format of @p blob, from its first bytes. */
[[nodiscard]] inline payload_format detect_payload_format(reloco::span<const std::byte> blob) noexcept {
  using detail::payload_starts_with;
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 3>{0x1F, 0x8B, 0x08})) {
    return payload_format::gzip;
  }
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 4>{0x04, 0x22, 0x4D, 0x18})) {
    return payload_format::lz4_frame;
  }
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 4>{0x02, 0x21, 0x4C, 0x18})) {
    return payload_format::lz4_legacy;
  }
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 6>{0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00})) {
    return payload_format::xz;
  }
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 4>{0x28, 0xB5, 0x2F, 0xFD})) {
    return payload_format::zstd;
  }
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 9>{0x89, 0x4C, 0x5A, 0x4F, 0x00, 0x0D, 0x0A, 0x1A, 0x0A})) {
    return payload_format::lzo;
  }
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 3>{0x42, 0x5A, 0x68}) && blob.size() > 3 &&
      static_cast<char>(blob[3]) >= '1' && static_cast<char>(blob[3]) <= '9') {
    return payload_format::bzip2;
  }
  if (payload_starts_with(blob, reloco::array<std::uint8_t, 3>{0x5D, 0x00, 0x00})) {
    return payload_format::lzma; // properties byte 0x5D (lc=3 lp=0 pb=2) and a little-endian dictionary size
  }
  if (blob.size() >= 2) {
    const auto cmf = static_cast<unsigned>(blob[0]);
    const auto flg = static_cast<unsigned>(blob[1]);
    if ((cmf & 0x0FU) == 8 && (cmf >> 4U) <= 7 && (cmf * 256U + flg) % 31U == 0) {
      return payload_format::zlib;
    }
  }
  return payload_format::unknown;
}

/**
 * @brief The uncompressed size @p blob declares, if its format records one: gzip's trailer (modulo 4 GiB; exact for
 * a single member), the content size of an LZ4 frame or of the first zstd frame, or for LZ4 legacy the 32-bit size
 * Linux appends to a compressed kernel. Linux appends that to a zstd kernel too, whose frame then has no content size:
 * the caller, who knows whether the blob is a kernel, can read it from there. A hint for sizing the output:
 * `decompress_payload` still checks bounds.
 */
[[nodiscard]] inline reloco::optional<std::uint64_t> uncompressed_size_hint(reloco::span<const std::byte> blob,
                                                                            payload_format format) noexcept {
  switch (format) {
  case payload_format::gzip:
  case payload_format::lz4_legacy:
    if (blob.size() >= 18) {
      return std::uint64_t{detail::payload_le32(blob, blob.size() - 4)};
    }
    break;
  case payload_format::lz4_frame:
    if (blob.size() >= 15 && (static_cast<unsigned>(blob[4]) & 0x08U) != 0) {
      return std::uint64_t{detail::payload_le32(blob, 6)} | (std::uint64_t{detail::payload_le32(blob, 10)} << 32U);
    }
    break;
  case payload_format::zstd:
    if (const auto frame = reloco::zstd_read_header(blob); frame && frame->has_value()) {
      return (*frame)->content_size;
    }
    break;
  default:
    break;
  }
  return reloco::nullopt;
}

/** @brief What `decompress_payload` took and wrote. */
struct decompress_result {
  /** @brief Input bytes used: every member and the zero padding between them. */
  std::size_t consumed{0};
  /** @brief Bytes written to the output. */
  std::size_t produced{0};
  /** @brief Members decoded (concatenated gzip/zlib streams, LZ4 and zstd frames; a legacy LZ4 run counts once). */
  std::size_t members{0};
};

namespace detail {

inline reloco::result<reloco::inflate_result>
decompress_member(payload_format format, reloco::span<const std::byte> in, reloco::span<std::byte> out,
                  reloco::inflate_workspace &work, reloco::optional<reloco::zstd_decoder &> zstd) noexcept {
  switch (format) {
  case payload_format::gzip:
    return reloco::gzip_decompress(in, out, work);
  case payload_format::zlib:
    return reloco::zlib_decompress(in, out, work);
  case payload_format::lz4_frame:
  case payload_format::lz4_legacy: {
    auto r = reloco::lz4_decompress_frame(in, out);
    if (!r) {
      return reloco::unexpected(r.error());
    }
    return reloco::inflate_result{r->consumed, r->produced};
  }
  case payload_format::zstd: {
    if (!zstd.has_value()) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    auto r = zstd->decompress(in, out);
    if (!r) {
      return reloco::unexpected(r.error());
    }
    return reloco::inflate_result{r->consumed, r->produced};
  }
  case payload_format::unknown:
    return reloco::unexpected(reloco::error::bad_message);
  default:
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
}

/** @brief Whether @p blob goes on with a member of @p format. Compressors that use several threads put frames that a
 * decoder skips between those of zstd. */
[[nodiscard]] inline bool payload_goes_on(reloco::span<const std::byte> blob, payload_format format) noexcept {
  return detect_payload_format(blob) == format ||
         (format == payload_format::zstd && blob.size() >= 4 && (payload_le32(blob, 0) & 0xFFFFFFF0U) == 0x184D2A50U);
}

[[nodiscard]] inline reloco::result<decompress_result>
decompress_members(reloco::span<const std::byte> blob, reloco::span<std::byte> out, reloco::inflate_workspace &work,
                   reloco::optional<reloco::zstd_decoder &> zstd, payload_format format) noexcept {
  decompress_result total;
  std::size_t pos = 0;
  for (;;) {
    auto member = decompress_member(format, blob.subspan(pos), out.subspan(total.produced), work, zstd);
    if (!member) {
      return reloco::unexpected(member.error());
    }
    if (member->consumed == 0) {
      break; // nothing decodable (cannot happen for a valid member; guards against looping)
    }
    pos += member->consumed;
    total.produced += member->produced;
    ++total.members;
    std::size_t next = pos;
    while (next < blob.size() && blob[next] == std::byte{0}) {
      ++next;
    }
    if (next == blob.size()) {
      pos = next; // trailing padding belongs to the payload
      break;
    }
    if (!payload_goes_on(blob.subspan(next), format)) {
      break; // not another member: leave it to the caller
    }
    pos = next;
  }
  total.consumed = pos;
  return total;
}

} // namespace detail

/**
 * @brief Decompresses @p blob, in format @p format, into @p out: every concatenated member of that format, with any
 * zero padding between them.
 */
[[nodiscard]] inline reloco::result<decompress_result> decompress_payload(reloco::span<const std::byte> blob,
                                                                          reloco::span<std::byte> out,
                                                                          payload_workspace &work,
                                                                          payload_format format) noexcept {
  return detail::decompress_members(blob, out, work.inflate, work.zstd, format);
}
/** @brief The same, but zstd is `error::unsupported_operation`. */
[[nodiscard]] inline reloco::result<decompress_result> decompress_payload(reloco::span<const std::byte> blob,
                                                                          reloco::span<std::byte> out,
                                                                          reloco::inflate_workspace &work,
                                                                          payload_format format) noexcept {
  return detail::decompress_members(blob, out, work, reloco::nullopt, format);
}

/** @brief `decompress_payload` with the format detected from @p blob's magic. */
[[nodiscard]] inline reloco::result<decompress_result>
decompress_payload(reloco::span<const std::byte> blob, reloco::span<std::byte> out, payload_workspace &work) noexcept {
  return decompress_payload(blob, out, work, detect_payload_format(blob));
}
/** @brief The same, but zstd is `error::unsupported_operation`. */
[[nodiscard]] inline reloco::result<decompress_result> decompress_payload(reloco::span<const std::byte> blob,
                                                                          reloco::span<std::byte> out,
                                                                          reloco::inflate_workspace &work) noexcept {
  return decompress_payload(blob, out, work, detect_payload_format(blob));
}

namespace uboot {

/**
 * @brief The payload format a uImage's `ih_comp` names. `none` maps to `unknown` (the payload is used as is);
 * U-Boot's `lz4` is the frame format.
 */
[[nodiscard]] constexpr payload_format payload_format_of(compression c) noexcept {
  switch (c) {
  case compression::gzip:
    return payload_format::gzip;
  case compression::lz4:
    return payload_format::lz4_frame;
  case compression::bzip2:
    return payload_format::bzip2;
  case compression::lzma:
    return payload_format::lzma;
  case compression::lzo:
    return payload_format::lzo;
  case compression::zstd:
    return payload_format::zstd;
  case compression::none:
    break;
  }
  return payload_format::unknown;
}

/**
 * @brief The format a FIT image node's `compression` property names ("none", "gzip", "lz4", "bzip2", "lzma",
 * "lzo", "zstd"); `unknown` for "none" and for anything else.
 */
[[nodiscard]] inline payload_format fit_payload_format(reloco::string_view name) noexcept {
  if (name == "gzip") {
    return payload_format::gzip;
  }
  if (name == "lz4") {
    return payload_format::lz4_frame;
  }
  if (name == "bzip2") {
    return payload_format::bzip2;
  }
  if (name == "lzma") {
    return payload_format::lzma;
  }
  if (name == "lzo") {
    return payload_format::lzo;
  }
  if (name == "zstd") {
    return payload_format::zstd;
  }
  return payload_format::unknown;
}

namespace detail {
template <typename Workspace>
[[nodiscard]] reloco::result<decompress_result> decompress_image(const image_view &image, reloco::span<std::byte> out,
                                                                 Workspace &work) noexcept {
  if (image.header.comp == compression::none) {
    if (out.size() < image.payload.size()) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    out.first(image.payload.size()).copy_from(image.payload);
    return decompress_result{image.payload.size(), image.payload.size(), 1};
  }
  const payload_format format = payload_format_of(image.header.comp);
  if (!payload_format_supported(format)) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  if (detect_payload_format(image.payload) != format) {
    return reloco::unexpected(reloco::error::bad_message); // the header and the payload disagree
  }
  return decompress_payload(image.payload, out, work, format);
}
} // namespace detail

/**
 * @brief Decompresses a verified uImage's payload into @p out according to its header. An uncompressed image is
 * copied. The payload must be one stream of the named format (`error::bad_message` otherwise).
 */
[[nodiscard]] inline reloco::result<decompress_result>
decompress_image(const image_view &image, reloco::span<std::byte> out, payload_workspace &work) noexcept {
  return detail::decompress_image(image, out, work);
}
/** @brief The same, but zstd is `error::unsupported_operation`. */
[[nodiscard]] inline reloco::result<decompress_result>
decompress_image(const image_view &image, reloco::span<std::byte> out, reloco::inflate_workspace &work) noexcept {
  return detail::decompress_image(image, out, work);
}

} // namespace uboot

} // namespace structo::boot
