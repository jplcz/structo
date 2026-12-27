// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board.hpp
 * @brief The I2C or SPI controller of each board, and what QEMU has behind it.
 */

#include <structo/hw/i2c_eeprom.hpp>
#include <structo/hw/i2c_ref.hpp>
#include <structo/hw/spi_nor.hpp>
#include <structo/hw/spi_ref.hpp>
#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>
#if defined(BOARD_q35)
#include "platform.hpp"
#include <structo/arch/x86/pci_config_port.hpp>
#include <structo/arch/x86/port_io_space.hpp>
#include <structo/arch/x86/smbus_ich.hpp>
#include <structo/pci/config_space.hpp>
#include <structo/pci/function.hpp>
#else
#include <structo/mmio_space.hpp>
#endif
#if defined(BOARD_zynq) || defined(BOARD_zcu102)
#include <structo/hw/spi_cadence.hpp>
#elif defined(BOARD_sifive_u)
#include <structo/hw/spi_sifive.hpp>
#elif defined(BOARD_sabrelite) || defined(BOARD_imx8mp)
#include <structo/hw/i2c_imx.hpp>
#elif defined(BOARD_vexpress)
#include <structo/hw/i2c_gpio.hpp>
#endif

#include <cstddef>
#include <cstdint>

namespace board {

struct env {
#if defined(BOARD_q35)
  std::uint64_t now_ms() const noexcept {
    std::uint32_t low, high;
    asm volatile("rdtsc" : "=a"(low), "=d"(high));
    return ((std::uint64_t{high} << 32) | low) >> 20; // 1 GHz on QEMU's emulated CPUs
  }
#else
  std::uint64_t now_ms() const noexcept { return platform::now_ms(); }
#endif
  void relax() const noexcept {}
};
inline constexpr env clock{};

#if !defined(BOARD_q35)
/** @brief The registers at @p address. */
inline structo::mmio_space_backend map(std::uintptr_t address) noexcept {
  return structo::mmio_space_backend(reinterpret_cast<volatile void *>(address), 0x1000);
}
#endif

// ---- SPI, with a NOR flash ----

#if defined(BOARD_zynq) || defined(BOARD_zcu102) || defined(BOARD_sifive_u)
#define BOARD_HAS_FLASH 1

#if defined(BOARD_zynq) // 16 MiB, does not describe itself
using controller = structo::hw::spi_cadence<env>;
inline constexpr std::uintptr_t registers = 0xE000'6000;
inline constexpr std::uint32_t flash_id = 0x20'BA18;
inline constexpr std::size_t flash_size = std::size_t{16} << 20, sector_size = 0x1'0000;
inline structo::hw::spi_nor_options flash_options() noexcept { return {}; }
#elif defined(BOARD_zcu102) // 1 MiB, and not even its ID tells that
using controller = structo::hw::spi_cadence<env>;
inline constexpr std::uintptr_t registers = 0xFF04'0000;
inline constexpr std::uint32_t flash_id = 0xBF'2505;
inline constexpr std::size_t flash_size = std::size_t{1} << 20, sector_size = 0x1000;
inline structo::hw::spi_nor_options flash_options() noexcept {
  structo::hw::spi_nor_options opts;
  opts.size = flash_size;
  opts.sector_size = sector_size;
  return opts;
}
#else                       // 32 MiB, with SFDP
using controller = structo::hw::spi_sifive<env>;
inline constexpr std::uintptr_t registers = 0x1004'0000;
inline constexpr std::uint32_t flash_id = 0x9D'7019;
inline constexpr std::size_t flash_size = std::size_t{32} << 20, sector_size = 0x1000;
inline structo::hw::spi_nor_options flash_options() noexcept { return {}; }
#endif

inline structo::hw::spi_ref spi() noexcept {
  static structo::mmio_space_backend window = map(registers);
  static controller bus{structo::io_space_ref<structo::device_io_space>(window), clock};
  static structo::hw::spi_device<controller> flash{bus, structo::hw::spi_config{0, 0, 25'000'000}};
  return structo::hw::spi_ref(flash);
}

#else

// ---- I2C, with an EEPROM ----

#if defined(BOARD_q35)
// QEMU has eight such chips, for memory modules, and all are empty.
inline constexpr std::uint8_t eeprom_address = 0x50, other_address = 0x51;
inline structo::hw::i2c_eeprom_options eeprom_options() noexcept { return {}; } // 256 bytes
#else
inline constexpr std::uint8_t eeprom_address = 0x50;
inline structo::hw::i2c_eeprom_options eeprom_options() noexcept {
  structo::hw::i2c_eeprom_options opts;
  opts.size = 32768;
  opts.page = 64;
  opts.address_bytes = 2;
  return opts;
}
#endif

#if defined(BOARD_sabrelite) || defined(BOARD_imx8mp)

inline reloco::result<structo::hw::i2c_ref> i2c() noexcept {
#if defined(BOARD_sabrelite)
  static structo::mmio_space_backend window = map(0x021A'0000);
#else
  static structo::mmio_space_backend window = map(0x30A2'0000);
#endif
  static structo::hw::i2c_imx<env> bus{structo::io_space_ref<structo::device_io_space>(window),
                                       clock,
                                       {structo::hw::i2c_imx_divider(66'000'000, 100'000)}};
  return structo::hw::i2c_ref(bus);
}

#elif defined(BOARD_vexpress)

/** @brief Two pins, with a register that sets them and one that clears them. */
class pins {
public:
  void scl(bool high) const noexcept { drive(1, high); }
  void sda(bool high) const noexcept { drive(2, high); }
  bool scl() const noexcept { return (lines() & 1) != 0; }
  bool sda() const noexcept { return (lines() & 2) != 0; }
  void delay() const noexcept {}

private:
  static volatile std::uint32_t &reg(std::uintptr_t offset) noexcept {
    return *reinterpret_cast<volatile std::uint32_t *>(0x1001'6000 + offset);
  }
  static std::uint32_t lines() noexcept { return reg(0); }
  static void drive(std::uint32_t line, bool high) noexcept { reg(high ? 0 : 4) = line; }
};
inline reloco::result<structo::hw::i2c_ref> i2c() noexcept {
  static pins lines;
  static structo::hw::i2c_gpio<pins> bus{lines};
  return structo::hw::i2c_ref(bus);
}

#else

inline reloco::result<structo::hw::i2c_ref> i2c() noexcept {
  static structo::arch::x86::port_io_backend ports;
  static structo::arch::x86::pci_config_port<> space{structo::io_space_ref<structo::port_io_space>(ports)};
  const structo::pci::function smbus(structo::pci::config_ref(space), {0, 31, 3});
  RELOCO_ASSIGN_OR_RETURN(const std::uint32_t kind, smbus.class_code());
  if (kind >> 8 != 0x0C05)
    return reloco::unexpected(reloco::error::not_found);
  RELOCO_ASSIGN_OR_RETURN(const std::uint32_t bar, smbus.read<std::uint32_t>(0x20));
  static structo::arch::x86::smbus_ich<env> bus{structo::io_space_ref<structo::port_io_space>(ports),
                                                static_cast<std::uint16_t>(bar & 0xFFE0), clock};
  RELOCO_RETURN_IF_ERROR(bus.enable(smbus));
  return structo::hw::i2c_ref(bus);
}

#endif
#endif

} // namespace board
