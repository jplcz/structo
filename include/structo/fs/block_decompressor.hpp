// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file block_decompressor.hpp
 * @brief What unpacks the blocks of a compressed filesystem (`squashfs.hpp`, `erofs.hpp`): only the formats that the
 * program names are part of it, and only their tables take memory.
 *
 * @code
 * using structo::fs::block_codec;
 * static structo::fs::block_decompressor<block_codec::zstd, block_codec::xz> unpack;   // about 38 KiB of tables
 * @endcode
 *
 * | | What it is | Tables |
 * |---|---|---|
 * | `zlib` | squashfs "gzip" | 3.3 KiB, shared with `deflate` |
 * | `deflate` | EROFS "deflate" | |
 * | `lz4` | both; a block, without a frame | none |
 * | `xz` | squashfs "xz" | 28 KiB, shared with `lzma` |
 * | `lzma` | EROFS "lzma" | |
 * | `zstd` | both | 10 KiB |
 *
 * Anything else that can be called as a `decompress_ref`, such as hardware, does as well.
 */

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/inflate.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/lz4.hpp>
#include <reloco/span.hpp>
#include <reloco/xz.hpp>
#include <reloco/zstd.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::fs {

enum class block_codec : std::uint8_t { zlib, deflate, lz4, xz, lzma, zstd };

/** @brief Unpacks all of the first span into the second, and gives the size of the result. `unsupported_operation` for
 * a format it does not know, `bad_message` for damaged data, `capacity_exceeded` if the second is too small. */
using decompress_ref = reloco::function_ref<reloco::result<std::size_t>(block_codec, reloco::span<const std::byte>,
                                                                        reloco::span<std::byte>)>;

/** @brief The memory of a compressed filesystem. It belongs to it alone. */
struct RELOCO_POINTER compressed_room {
  reloco::span<std::byte> block;  ///< At least a block of the disk.
  reloco::span<std::byte> packed; ///< For what is still packed.
  reloco::span<std::byte> plain;  ///< For what was unpacked.
};
/** @brief The least that each part of a `compressed_room` has to have. */
struct compressed_sizes {
  std::size_t block{0};
  std::size_t packed{0};
  std::size_t plain{0};
};

namespace detail {
template <bool Used> struct inflate_tables {};
template <> struct inflate_tables<true> {
  reloco::inflate_workspace inflate{};
};
template <bool Used> struct lzma_tables {};
template <> struct lzma_tables<true> {
  reloco::lzma_workspace lzma{};
};
template <bool Used> struct zstd_tables {};
template <> struct zstd_tables<true> {
  reloco::zstd_decoder zstd{};
};
} // namespace detail

/** @brief Unpacks the formats @p Codecs. Make it a static or a member: see the table above for its size. */
template <block_codec... Codecs> class block_decompressor {
  static constexpr bool has(block_codec c) noexcept { return ((c == Codecs) || ...); }
  static constexpr bool inflates = has(block_codec::zlib) || has(block_codec::deflate);
  static constexpr bool lzmas = has(block_codec::xz) || has(block_codec::lzma);

public:
  block_decompressor() noexcept = default;
  block_decompressor(const block_decompressor &) = delete;
  block_decompressor &operator=(const block_decompressor &) = delete;

  reloco::result<std::size_t> operator()(block_codec codec, reloco::span<const std::byte> in,
                                         reloco::span<std::byte> out) noexcept {
    if (!has(codec)) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    if constexpr (inflates) {
      if (codec == block_codec::zlib) {
        return size_of(reloco::zlib_decompress(in, out, inflate_.inflate));
      }
      if (codec == block_codec::deflate) {
        return size_of(reloco::inflate(in, out, inflate_.inflate));
      }
    }
    if constexpr (lzmas) {
      if (codec == block_codec::xz) {
        return size_of(reloco::xz_decompress(in, out, lzma_.lzma));
      }
      if (codec == block_codec::lzma) {
        return size_of(reloco::lzma_decompress(in, out, lzma_.lzma));
      }
    }
    if constexpr (has(block_codec::zstd)) {
      if (codec == block_codec::zstd) {
        return size_of(zstd_.zstd.decompress(in, out));
      }
    }
    if constexpr (has(block_codec::lz4)) {
      return reloco::lz4_decompress_block(in, out);
    } else {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
  }

private:
  template <typename R> static reloco::result<std::size_t> size_of(const R &r) noexcept {
    if (!r) {
      return reloco::unexpected(r.error());
    }
    return static_cast<std::size_t>(r->produced);
  }

  detail::inflate_tables<inflates> inflate_{};
  detail::lzma_tables<lzmas> lzma_{};
  detail::zstd_tables<has(block_codec::zstd)> zstd_{};
};

} // namespace structo::fs
