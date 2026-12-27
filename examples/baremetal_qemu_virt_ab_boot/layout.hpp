// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file layout.hpp
 * @brief What is where in the flash of this example, for the boot loader, the programs and `make_flash.cpp`:
 *
 * a sector for the boot loader's counter, the two slots, and, in place of a network, the updates to download.
 */

#include <reloco/array.hpp>
#include <reloco/firmware_update.hpp>
#include <reloco/flash_store.hpp>

#include <cstddef>
#include <cstdint>

namespace example {

inline constexpr std::size_t slot_data = 0x2'0000; ///< For the header and the program, at least.
inline constexpr std::size_t download_size = 0x2'0000;
inline constexpr std::size_t image_offset = 128;
inline constexpr std::uint32_t product = 0x5354'4142;

// The first program, one that does not work, and one that fixes a security hole: it has a higher epoch.
inline constexpr std::uint32_t first_version = 0x0100'0001;
inline constexpr std::uint32_t broken_version = 0x0100'0002;
inline constexpr std::uint32_t last_version = 0x0200'0003;

inline constexpr std::size_t slot_sectors(std::size_t sector_size) noexcept {
  return (slot_data + sector_size - 1) / sector_size + 1;
}
inline reloco::firmware_layout firmware(std::size_t sector_size) noexcept {
  reloco::firmware_layout out;
  out.sectors = slot_sectors(sector_size);
  out.first_sector = {1, 1 + out.sectors};
  out.image_offset = image_offset;
  out.product = product;
  return out;
}
/** @brief Where download @p n is: its header, and from `image_offset` on the program. */
inline constexpr std::size_t download(std::size_t sector_size, std::size_t n) noexcept {
  return (1 + 2 * slot_sectors(sector_size)) * sector_size + n * download_size;
}

/** @brief The key that `make_flash.cpp` signs with. A real one is a secret that no device has. */
inline constexpr reloco::array<std::byte, 32> signing_key{std::byte{'t'}, std::byte{'e'}, std::byte{'s'},
                                                          std::byte{'t'}};
/** @brief What belongs to it: the only thing the boot loader has. */
inline constexpr reloco::array<std::byte, 32> public_key{
    std::byte{0x38}, std::byte{0xDA}, std::byte{0x20}, std::byte{0x4B}, std::byte{0x40}, std::byte{0xCB},
    std::byte{0x18}, std::byte{0x10}, std::byte{0x0A}, std::byte{0xA6}, std::byte{0x64}, std::byte{0xF4},
    std::byte{0xE5}, std::byte{0x2D}, std::byte{0x95}, std::byte{0xCC}, std::byte{0x19}, std::byte{0x62},
    std::byte{0x8D}, std::byte{0xB5}, std::byte{0xAC}, std::byte{0x59}, std::byte{0x37}, std::byte{0x01},
    std::byte{0xB6}, std::byte{0x7E}, std::byte{0xEB}, std::byte{0x3B}, std::byte{0x4A}, std::byte{0x52},
    std::byte{0x5A}, std::byte{0x0F}};

} // namespace example
