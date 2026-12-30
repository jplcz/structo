// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file crypt_disk.hpp
 * @brief A disk whose data is encrypted on the disk below it, in the format of Linux's dm-crypt (`aes-xts-plain64`).
 *
 * @code
 * reloco::aes_256_xts cipher(key);                              // reloco/xts.hpp: needs a crypto library
 * structo::hw::crypt_disk disk(cipher, partition, memory);      // memory: 4096 bytes, or more to be faster
 * structo::hw::block_device_ref(disk).try_read_blocks(...);
 * @endcode
 *
 * Where the key comes from is up to you: a TPM (`tpm/`), a secret in fuses with `reloco/hkdf.hpp`, or a password with
 * `reloco/password.hpp`. This does not read the header of a LUKS partition.
 *
 * This keeps the data secret from who gets the disk while it is off. It does not notice changes: who can write to the
 * disk can bring back old sectors, or turn 16 bytes at a time into garbage. For what only is read, put a `verity_disk`
 * above it.
 */

#include "block_device_ref.hpp"

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/value_ref.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

/** @brief As in the table of dm-crypt. */
struct crypt_options {
  std::uint32_t sector_size{512}; ///< What is encrypted as one: 512, 1024, 2048 or 4096 bytes.
  /** @brief The number of the disk's first sector, counted in 512 bytes: `iv_offset`. A multiple of `sector_size`. */
  std::uint64_t first_sector{0};
  bool large_sectors{false}; ///< Numbers count in `sector_size`, not in 512 bytes: `iv_large_sectors`.
};

/** @brief `Cipher` encrypts and decrypts a sector in place, as `reloco::aes_256_xts` does:
 * `result<void> encrypt(span<std::byte> sector, std::uint64_t number)`, and `decrypt`. */
template <typename Cipher> class RELOCO_POINTER crypt_disk {
public:
  /** @brief @p memory is for what is written, one block of this disk at least. If the options do not fit to @p below,
   * or there is too little memory, `block_size` is 0 and everything fails. */
  crypt_disk(Cipher &cipher RELOCO_LIFETIMEBOUND, block_device_ref below RELOCO_LIFETIMEBOUND,
             span<std::byte> memory RELOCO_LIFETIMEBOUND, const crypt_options &options = {}) noexcept
      : cipher_(cipher), below_(below), memory_(memory), options_(options) {
    const std::size_t sector = options.sector_size;
    const std::size_t size = std::max(sector, below.block_size());
    if (sector < 512 || sector > 4096 || (sector & (sector - 1)) != 0 || below.block_size() == 0 ||
        size % sector != 0 || size % below.block_size() != 0 || options.first_sector % (sector / 512) != 0 ||
        memory.size() < size) {
      return;
    }
    block_size_ = size;
    memory_ = memory.first(memory.size() - memory.size() % size);
  }

  [[nodiscard]] std::size_t block_size() const noexcept { return block_size_; }
  [[nodiscard]] std::uint64_t block_count() const noexcept {
    return block_size_ == 0 ? 0 : below_.block_count() / (block_size_ / below_.block_size());
  }

private:
  friend struct block_device_traits<crypt_disk>;

  [[nodiscard]] result<void> read(std::uint64_t lba, span<std::byte> out) noexcept {
    auto r = below_.try_read_blocks(lba * (block_size_ / below_.block_size()), out);
    if (r) {
      r = crypt(false, lba, out);
    }
    if (!r) {
      out.fill(std::byte{0});
    }
    return r;
  }
  [[nodiscard]] result<void> write(std::uint64_t lba, span<const std::byte> data) noexcept {
    while (!data.empty()) {
      const span<std::byte> part = memory_.first(std::min(memory_.size(), data.size()));
      part.copy_from(data.first(part.size()));
      if (auto r = crypt(true, lba, part); !r) {
        part.fill(std::byte{0}); // it may not be encrypted
        return r;
      }
      if (auto r = below_.try_write_blocks(lba * (block_size_ / below_.block_size()), part); !r) {
        return r;
      }
      data = data.subspan(part.size());
      lba += part.size() / block_size_;
    }
    return {};
  }
  [[nodiscard]] result<void> crypt(bool encrypting, std::uint64_t lba, span<std::byte> data) noexcept {
    const std::size_t step = options_.sector_size;
    std::uint64_t number = options_.first_sector + lba * (block_size_ / 512);
    for (; !data.empty(); data = data.subspan(step), number += step / 512) {
      const std::uint64_t n = options_.large_sectors ? number / (step / 512) : number;
      if (auto r = encrypting ? cipher_->encrypt(data.first(step), n) : cipher_->decrypt(data.first(step), n); !r) {
        return r;
      }
    }
    return {};
  }

  reloco::value_ref<Cipher> cipher_;
  block_device_ref below_;
  span<std::byte> memory_;
  crypt_options options_;
  std::size_t block_size_{0};
};

template <typename Cipher> struct block_device_traits<crypt_disk<Cipher>> {
  using disk = crypt_disk<Cipher>;
  static std::size_t block_size(disk &d) noexcept { return d.block_size(); }
  static std::uint64_t block_count(disk &d) noexcept { return d.block_count(); }
  static result<void> try_read_blocks(disk &d, std::uint64_t lba, span<std::byte> out) noexcept {
    return d.read(lba, out);
  }
  static result<void> try_write_blocks(disk &d, std::uint64_t lba, span<const std::byte> data) noexcept {
    return d.write(lba, data);
  }
  static result<void> try_flush(disk &d) noexcept { return d.below_.try_flush(); }
  static bool is_read_only(disk &d) noexcept { return d.below_.is_read_only(); }
  static bool is_available(disk &d) noexcept { return d.below_.is_available(); }
};

} // namespace structo::hw
