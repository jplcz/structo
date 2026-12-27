// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file dma_region.hpp
 * @brief `structo::dma_region`: memory a device reads and writes too, as the CPU and the device address it.
 *
 * Drivers here take their rings, queues and buffers from one region the caller supplies, and cut it up with
 * `take_front()`. The memory must be
 * - physically contiguous for the device (or made so by an IOMMU);
 * - coherent: uncached, or kept coherent by the platform. Drivers do no cache maintenance;
 * - owned by the region's user until the device has stopped using it.
 *
 * Access is by value only: `load`/`store` are single volatile accesses (what the device may change at any moment:
 * flags, indices, descriptors), `read`/`write` copy bytes. `bytes()` views a part the device has finished with.
 */

#include "phys_addr.hpp"

#include <reloco/detail/assert.hpp>
#include <reloco/endian.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace structo {

class RELOCO_POINTER dma_region {
public:
  using bus_address = phys_addr<void, dma_bus_space>;

  constexpr dma_region() noexcept = default;
  /** @param cpu The memory as the CPU reaches it. @param bus The address the device uses for its first byte. */
  constexpr dma_region(reloco::span<std::uint8_t> cpu RELOCO_LIFETIMEBOUND, bus_address bus) noexcept
      : cpu_(cpu), bus_(bus) {}

  [[nodiscard]] constexpr std::size_t size() const noexcept { return cpu_.size(); }
  [[nodiscard]] constexpr std::uint64_t bus() const noexcept { return bus_.value; }
  /** @brief The device's address of byte @p offset. */
  [[nodiscard]] constexpr std::uint64_t bus_at(std::size_t offset) const noexcept { return bus_.value + offset; }

  /** @brief The @p size bytes at @p offset. Traps if they are not all inside. */
  [[nodiscard]] dma_region part(std::size_t offset, std::size_t size) const noexcept RELOCO_LIFETIMEBOUND {
    return dma_region(cpu_.subspan(offset, size), bus_address{bus_.value + offset});
  }

  /**
   * @brief Cuts @p size bytes, whose bus address is a multiple of @p align (a power of two), off the front and
   * zeroes them. `error::out_of_range` if too little is left.
   */
  [[nodiscard]] reloco::result<dma_region> take_front(std::size_t size, std::size_t align) noexcept {
    const auto skip = static_cast<std::size_t>((~bus_.value + 1) & (align - 1));
    if (skip > cpu_.size() || size > cpu_.size() - skip)
      return reloco::unexpected(reloco::error::out_of_range);
    const dma_region taken(cpu_.subspan(skip, size), bus_address{bus_.value + skip});
    cpu_ = cpu_.subspan(skip + size, cpu_.size() - skip - size);
    bus_ = bus_address{bus_.value + skip + size};
    taken.zero();
    return taken;
  }

  /** @brief One volatile read of the @p T at @p offset. Traps if it is outside or misaligned. */
  template <typename T> [[nodiscard]] T load(std::size_t offset) const noexcept {
    const volatile T *const at = word<T>(offset);
    RELOCO_UNSAFE("word() checked that an aligned T lies at at") { return *at; }
  }
  /** @brief One volatile write of the @p T at @p offset. Traps if it is outside or misaligned. */
  template <typename T> void store(std::size_t offset, T value) const noexcept {
    volatile T *const at = word<T>(offset);
    RELOCO_UNSAFE("word() checked that an aligned T lies at at") { *at = value; }
  }

  /** @brief `load`/`store` of a value the device keeps in little-endian order. */
  template <typename T> [[nodiscard]] T load_le(std::size_t offset) const noexcept { return little(load<T>(offset)); }
  template <typename T> void store_le(std::size_t offset, T value) const noexcept { store<T>(offset, little(value)); }

  void write(std::size_t offset, reloco::span<const std::uint8_t> src) const noexcept {
    cpu_.subspan(offset, src.size()).copy_from(src);
  }
  void read(std::size_t offset, reloco::span<std::uint8_t> dst) const noexcept {
    dst.copy_from(reloco::span<const std::uint8_t>(cpu_.subspan(offset, dst.size())));
  }
  void zero() const noexcept {
    for (std::uint8_t &b : cpu_)
      b = 0;
  }

  /** @brief The @p size bytes at @p offset, for memory the device is not writing. */
  [[nodiscard]] reloco::span<std::uint8_t> bytes(std::size_t offset,
                                                 std::size_t size) const noexcept RELOCO_LIFETIMEBOUND {
    return cpu_.subspan(offset, size);
  }

private:
  template <typename T> [[nodiscard]] static constexpr T little(T v) noexcept {
    return reloco::native_byte_order == reloco::byte_order::little ? v : reloco::byteswap(v);
  }
  template <typename T> [[nodiscard]] volatile T *word(std::size_t offset) const noexcept RELOCO_LIFETIMEBOUND {
    static_assert(std::is_unsigned_v<T> && sizeof(T) <= 8, "single accesses are of 1, 2, 4 or 8 byte words");
    const auto words = cpu_.subspan(offset, sizeof(T)).template try_cast_to<T>();
    RELOCO_ASSERT_MSG(words.has_value(), "dma_region: misaligned access");
    return words->data();
  }

  reloco::span<std::uint8_t> cpu_{};
  bus_address bus_{};
};

} // namespace structo
