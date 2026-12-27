// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file block_flash.hpp
 * @brief `structo::boot::block_flash`: a disk, or a partition of one, as the `Flash` of reloco's `firmware_slots` and
 * `flash_store`, and of `ab_loader`.
 *
 * @code
 * hw::block_device_ref disk = ...;                       // eMMC, NVMe, USB; or a partition_device
 * reloco::array<std::byte, 4096> work;                   // at least one block; more is faster
 * boot::block_flash flash(disk, 65536, work);            // "sectors" of 64 KiB
 * @endcode
 *
 * What it erases is overwritten, so an update writes everything twice. Each step is flushed before the next one, as
 * these formats need it; the disk must write a single block whole or not at all when it loses power.
 */

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/flash_store.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/hw/block_device_ref.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::boot {

class RELOCO_POINTER block_flash {
public:
  /**
   * @param sector_size What `erase()` clears: a multiple of the block size.
   * @param work Blocks that are changed in part go through this.
   */
  block_flash(hw::block_device_ref disk RELOCO_LIFETIMEBOUND, std::size_t sector_size,
              reloco::span<std::byte> work RELOCO_LIFETIMEBOUND) noexcept
      : disk_(disk), work_(work), sector_size_(sector_size) {
    const std::size_t block = disk_.block_size();
    if (block < program_size || block % program_size != 0 || work_.size() < block || sector_size_ == 0 ||
        sector_size_ % block != 0)
      return; // geometry() has no sectors
    work_ = work_.first(work_.size() - work_.size() % block);
    const std::uint64_t sectors = disk_.block_count() / (sector_size_ / block);
    constexpr std::size_t most = ~std::size_t{0};
    sector_count_ = sectors > most / sector_size_ ? most / sector_size_ : static_cast<std::size_t>(sectors);
  }

  [[nodiscard]] reloco::flash_geometry geometry() const noexcept {
    return {sector_size_, sector_count_, program_size, erased};
  }

  [[nodiscard]] reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, out.size()));
    return disk_.try_read_bytes(at, out, work_);
  }

  [[nodiscard]] reloco::result<void> program(std::size_t at, reloco::span<const std::byte> data) noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, data.size()));
    const std::size_t block = disk_.block_size();
    // Marks say that what was written before them is there.
    RELOCO_RETURN_IF_ERROR(disk_.try_flush());
    while (!data.empty()) {
      const std::size_t skip = at % block;
      std::size_t n = data.size() - data.size() % block;
      if (skip == 0 && n != 0) {
        RELOCO_RETURN_IF_ERROR(disk_.try_write_blocks(at / block, data.first(n)));
      } else {
        n = std::min(block - skip, data.size());
        const reloco::span<std::byte> whole = work_.first(block);
        RELOCO_RETURN_IF_ERROR(disk_.try_read_blocks(at / block, whole));
        whole.subspan(skip, n).copy_from(data.first(n));
        RELOCO_RETURN_IF_ERROR(disk_.try_write_blocks(at / block, whole));
      }
      at += n;
      data = data.subspan(n);
    }
    return disk_.try_flush();
  }

  [[nodiscard]] reloco::result<void> erase(std::size_t sector) noexcept {
    if (sector >= sector_count_)
      return reloco::unexpected(reloco::error::out_of_bounds);
    const std::size_t block = disk_.block_size();
    work_.fill(erased);
    for (std::size_t done = 0; done < sector_size_;) {
      const std::size_t n = std::min(work_.size(), sector_size_ - done);
      RELOCO_RETURN_IF_ERROR(disk_.try_write_blocks((sector * sector_size_ + done) / block, work_.first(n)));
      done += n;
    }
    return disk_.try_flush();
  }

private:
  static constexpr std::size_t program_size = 32;
  static constexpr std::byte erased{0xFF};

  [[nodiscard]] reloco::result<void> check(std::size_t at, std::size_t size) const noexcept {
    const std::size_t all = sector_count_ * sector_size_;
    return at > all || size > all - at ? reloco::unexpected(reloco::error::out_of_bounds) : reloco::result<void>();
  }

  hw::block_device_ref disk_;
  reloco::span<std::byte> work_;
  std::size_t sector_size_;
  std::size_t sector_count_ = 0;
};

} // namespace structo::boot
