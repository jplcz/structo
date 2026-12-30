// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file verity_disk.hpp
 * @brief A disk that checks everything it reads against one hash, as Linux's dm-verity does, for system partitions that
 * nobody may change.
 *
 * @code
 * structo::hw::verity_area image(system_partition);
 * structo::hw::verity_area tree(hash_partition, 4096);                // where the tree begins, in bytes
 * structo::hw::verity_disk disk(shape, root, memory, image, tree);    // shape.reader_memory(blocks) bytes
 * auto fs = structo::fs::squashfs_filesystem::try_mount(structo::hw::block_device_ref(disk), ...);
 * @endcode
 *
 * A read fails with `error::security_violation` if the image or the tree was changed.
 *
 * `shape` and `root` have to come from where an attacker cannot change them: from a signed boot image, for example. The
 * superblock that `veritysetup format` writes in front of the tree is **not** such a place. `verity_superblock` reads
 * it, so that the shape does not have to be kept elsewhere. With a trusted root and a changed superblock, an attacker
 * can make the disk look shorter, or show blocks of the tree instead of the image, but no data of their own; to rule
 * that out too, compare `image_size` with the right one.
 *
 * The tree is made by `veritysetup format`, or by `reloco::merkle_writer` with `write_verity_superblock`. See
 * `reloco/merkle_tree.hpp`, which does the work.
 *
 * @warning Without a RELOCO_CRYPTO_* macro, reloco's own code does this. It is NOT meant for security: nobody reviewed
 * it, and it is not hardened. Whatever needs to be secure must choose a proper crypto library instead of that fallback
 * (see reloco's digest.hpp).
 */

#include "block_device_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/digest.hpp>
#include <reloco/endian.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/merkle_tree.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

/** @brief A part of a disk, from a byte that begins a block, as `reloco::merkle_reader` and `merkle_writer` use it. */
class RELOCO_POINTER verity_area {
public:
  constexpr explicit verity_area(block_device_ref disk RELOCO_LIFETIMEBOUND, std::uint64_t from = 0) noexcept
      : disk_(disk), from_(from) {}

  /** @brief `invalid_argument` if @p at or the size is not that of whole blocks of the disk. */
  [[nodiscard]] result<void> read(std::uint64_t at, span<std::byte> out) const noexcept {
    const auto lba = block(at);
    return lba ? disk_.try_read_blocks(*lba, out) : result<void>(reloco::unexpected(lba.error()));
  }
  [[nodiscard]] result<void> write(std::uint64_t at, span<const std::byte> data) const noexcept {
    const auto lba = block(at);
    return lba ? disk_.try_write_blocks(*lba, data) : result<void>(reloco::unexpected(lba.error()));
  }

  [[nodiscard]] bool is_available() const noexcept { return disk_.is_available(); }

private:
  [[nodiscard]] result<std::uint64_t> block(std::uint64_t at) const noexcept {
    const std::uint64_t size = disk_.block_size();
    if (size == 0 || at > ~std::uint64_t{0} - from_ || (from_ + at) % size != 0) {
      return reloco::unexpected(error::invalid_argument);
    }
    return (from_ + at) / size;
  }

  block_device_ref disk_;
  std::uint64_t from_;
};

/** @brief What `veritysetup format` writes in front of the tree. It is a view of the bytes that were read. */
class RELOCO_POINTER verity_superblock {
public:
  static constexpr std::size_t size = 512;

  /** @brief @p bytes, at least 512, from where the tree's area begins. `not_found` if there is no superblock,
   * `unsupported_operation` for blocks of different sizes in image and tree and for the format of Chrome OS (0),
   * `invalid_argument` if it makes no sense. */
  [[nodiscard]] static result<verity_superblock> try_parse(span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept {
    if (bytes.size() < size) {
      return reloco::unexpected(error::invalid_argument);
    }
    verity_superblock out(bytes.first(size));
    if (out.number<std::uint64_t>(0) != magic) {
      return reloco::unexpected(error::not_found);
    }
    if (out.number<std::uint32_t>(8) != 1 || out.number<std::uint32_t>(12) != 1 ||
        out.number<std::uint32_t>(64) != out.number<std::uint32_t>(68)) {
      return reloco::unexpected(error::unsupported_operation);
    }
    const std::uint64_t block = out.number<std::uint32_t>(64);
    const std::uint64_t blocks = out.number<std::uint64_t>(72);
    if (block < 512 || blocks > (std::uint64_t{1} << 62U) / block || out.number<std::uint16_t>(80) > 256 ||
        !out.shape().is_valid()) {
      return reloco::unexpected(error::invalid_argument);
    }
    return out;
  }

  /** @brief The size of the image, of the blocks, and the salt. */
  [[nodiscard]] reloco::merkle_shape shape() const noexcept RELOCO_LIFETIMEBOUND {
    reloco::merkle_shape out;
    out.block_size = number<std::uint32_t>(64);
    out.image_size = number<std::uint64_t>(72) * out.block_size;
    out.salt = bytes_.subspan(88, number<std::uint16_t>(80));
    return out;
  }
  /** @brief Such as "sha256", which is what `verity_disk` takes by default. */
  [[nodiscard]] string_view algorithm() const noexcept RELOCO_LIFETIMEBOUND {
    const span<const std::byte> name = bytes_.subspan(32, 32);
    std::size_t n = 0;
    while (n < name.size() && name[n] != std::byte{0}) {
      ++n;
    }
    return string_view::from_bytes(name.first(n));
  }
  [[nodiscard]] span<const std::byte> uuid() const noexcept RELOCO_LIFETIMEBOUND { return bytes_.subspan(16, 16); }

  /** @brief Where the tree begins, in bytes, if this superblock was at @p at. */
  [[nodiscard]] std::uint64_t tree_begins(std::uint64_t at) const noexcept {
    const std::uint64_t block = number<std::uint32_t>(64);
    return reloco::saturating_next_multiple_of<std::uint64_t>(reloco::saturating_sum(at, size), block);
  }

private:
  friend result<void> write_verity_superblock(span<std::byte>, const reloco::merkle_shape &, span<const std::byte>,
                                              string_view) noexcept;
  static constexpr std::uint64_t magic = 0x797469726576U; // "verity" and two zeros

  explicit verity_superblock(span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept : bytes_(bytes) {}
  template <typename T> [[nodiscard]] T number(std::size_t at) const noexcept {
    return reloco::try_load<T, reloco::byte_order::little>(bytes_.subspan(at)).value();
  }

  span<const std::byte> bytes_;
};

/** @brief Writes a superblock to @p out, which has 512 bytes at least; what is behind it becomes 0. It belongs in front
 * of a tree that `reloco::merkle_writer` made with the same @p shape and the hash called @p algorithm, at least one
 * block before it. @p uuid is a name of 16 bytes for the image, or empty. */
[[nodiscard]] inline result<void> write_verity_superblock(span<std::byte> out, const reloco::merkle_shape &shape,
                                                          span<const std::byte> uuid = {},
                                                          string_view algorithm = "sha256") noexcept {
  if (out.size() < verity_superblock::size || !shape.is_valid() || shape.image_size % shape.block_size != 0 ||
      (!uuid.empty() && uuid.size() != 16) || algorithm.empty() || algorithm.size() > 31) {
    return reloco::unexpected(error::invalid_argument);
  }
  out.fill(std::byte{0});
  const auto put = [](span<std::byte> to, auto value) noexcept {
    reloco::try_store<reloco::byte_order::little>(to, value).value();
  };
  put(out, verity_superblock::magic);
  put(out.subspan(8), std::uint32_t{1});
  put(out.subspan(12), std::uint32_t{1});
  out.subspan(16, uuid.size()).copy_from(uuid);
  out.subspan(32, algorithm.size()).copy_from(algorithm.as_bytes());
  put(out.subspan(64), shape.block_size);
  put(out.subspan(68), shape.block_size);
  put(out.subspan(72), shape.blocks());
  put(out.subspan(80), static_cast<std::uint16_t>(shape.salt.size()));
  out.subspan(88, shape.salt.size()).copy_from(shape.salt);
  return {};
}

/** @brief The checked disk: read-only, with blocks of the tree's size. It stays where it is made. */
template <typename Hash = reloco::sha256_hasher> class RELOCO_POINTER basic_verity_disk {
public:
  using digest_type = typename Hash::digest_type;

  /** @brief @p memory is for `shape.reader_memory<Hash>(blocks)`; more blocks of the tree make it faster. With a shape
   * that is not possible, or not of whole blocks, or too little memory, every read fails. */
  basic_verity_disk(const reloco::merkle_shape &shape, const digest_type &root,
                    span<std::byte> memory RELOCO_LIFETIMEBOUND, const verity_area &image RELOCO_LIFETIMEBOUND,
                    const verity_area &tree RELOCO_LIFETIMEBOUND) noexcept
      : reader_(shape, root, memory, image, tree), image_(image), size_(shape.is_valid() ? shape.image_size : 0),
        block_size_(shape.is_valid() ? shape.block_size : 0) {
    if (block_size_ != 0 && size_ % block_size_ != 0) {
      size_ = 0;
    }
  }

  [[nodiscard]] std::size_t block_size() const noexcept { return block_size_; }
  [[nodiscard]] std::uint64_t block_count() const noexcept { return block_size_ == 0 ? 0 : size_ / block_size_; }

private:
  friend struct block_device_traits<basic_verity_disk>;

  reloco::merkle_reader<const verity_area, const verity_area, Hash> reader_;
  reloco::value_ref<const verity_area> image_;
  std::uint64_t size_;
  std::size_t block_size_;
};
using verity_disk = basic_verity_disk<>;

template <typename Hash> struct block_device_traits<basic_verity_disk<Hash>> {
  using disk = basic_verity_disk<Hash>;
  static std::size_t block_size(disk &d) noexcept { return d.block_size(); }
  static std::uint64_t block_count(disk &d) noexcept { return d.block_count(); }
  static result<void> try_read_blocks(disk &d, std::uint64_t lba, span<std::byte> out) noexcept {
    return d.reader_.read(lba * d.block_size_, out);
  }
  static bool is_available(disk &d) noexcept { return d.image_->is_available(); }
};

} // namespace structo::hw
