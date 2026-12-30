// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file config_space.hpp
 * @brief PCI and PCI Express configuration space: function addresses, the register map, and access.
 *
 * Configuration space is one more I/O address space: `pci::config_ref` is an `io_space_ref<pci::config_io_space>`
 * whose addresses pack bus, device, function and register the way ECAM lays them out (`bus << 20 | device << 15 |
 * function << 12 | register`). Two backends come with structo:
 *
 * - `pci::ecam`: the memory-mapped window every PCI Express host has (`acpi::mcfg`, devicetree
 *   `pci-host-ecam-generic`);
 * - `arch::x86::pci_config_port`: the legacy `0xCF8`/`0xCFC` ports, which reach the first 256 bytes only.
 *
 * A host bridge with its own access method specializes `io_space_traits` for its class.
 *
 * @code
 * structo::mmio_space_backend window(ecam_virt, 256u << 20);
 * structo::io_space_ref<structo::device_io_space> regs(window);
 * structo::pci::ecam<> ecam(regs, 0, 0, 255); // window offset, first and last bus
 * structo::pci::config_ref config(ecam);
 * auto id = config.read(structo::pci::config_address<std::uint32_t>({0, 1, 0}, structo::pci::reg::vendor_id));
 * @endcode
 */

#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>

#include <cstdint>

namespace structo::pci {

/** @brief The address space of PCI configuration registers. */
struct config_io_space {};

/** @brief Type-erased access to one segment's configuration space. */
using config_ref = io_space_ref<config_io_space>;

/** @brief Bus, device and function of a PCI function. */
struct address {
  std::uint8_t bus = 0;
  std::uint8_t device = 0;   ///< 0-31
  std::uint8_t function = 0; ///< 0-7

  /** @brief The 16-bit Requester ID: what an ITS, an IOMMU or a remapping table knows the function by. */
  [[nodiscard]] constexpr std::uint16_t requester_id() const noexcept {
    return static_cast<std::uint16_t>((bus << 8) | ((device & 31) << 3) | (function & 7));
  }
  [[nodiscard]] static constexpr address from_requester_id(std::uint16_t rid) noexcept {
    return {static_cast<std::uint8_t>(rid >> 8), static_cast<std::uint8_t>((rid >> 3) & 31),
            static_cast<std::uint8_t>(rid & 7)};
  }
  [[nodiscard]] friend constexpr bool operator==(address a, address b) noexcept {
    return a.requester_id() == b.requester_id();
  }
  [[nodiscard]] friend constexpr bool operator!=(address a, address b) noexcept { return !(a == b); }
};

/** @brief The address of register @p offset (0 to 0xFFF) of function @p fn. */
template <typename T>
[[nodiscard]] constexpr io_address<T, config_io_space> config_address(address fn, std::uint32_t offset) noexcept {
  return io_address<T, config_io_space>{(std::uint64_t{fn.requester_id()} << 12) | (offset & 0xFFFu)};
}

/** @brief Standard configuration registers. */
namespace reg {
inline constexpr std::uint32_t vendor_id = 0x00;
inline constexpr std::uint32_t device_id = 0x02;
inline constexpr std::uint32_t command = 0x04;
inline constexpr std::uint32_t status = 0x06;
inline constexpr std::uint32_t class_revision = 0x08;
inline constexpr std::uint32_t header_type = 0x0E;
inline constexpr std::uint32_t bar0 = 0x10;
inline constexpr std::uint32_t primary_bus = 0x18; // Bridges: primary, secondary, subordinate, latency timer.
inline constexpr std::uint32_t io_base = 0x1C;
inline constexpr std::uint32_t subsystem_vendor_id = 0x2C;
inline constexpr std::uint32_t subsystem_id = 0x2E;
inline constexpr std::uint32_t memory_base = 0x20;
inline constexpr std::uint32_t prefetch_base = 0x24;
inline constexpr std::uint32_t prefetch_base_upper = 0x28;
inline constexpr std::uint32_t prefetch_limit_upper = 0x2C;
inline constexpr std::uint32_t io_base_upper = 0x30;
inline constexpr std::uint32_t capabilities = 0x34;
inline constexpr std::uint32_t interrupt_line = 0x3C;
inline constexpr std::uint32_t interrupt_pin = 0x3D;
inline constexpr std::uint32_t extended_capabilities = 0x100;
} // namespace reg

/** @brief Bits of the command register. */
namespace command {
inline constexpr std::uint16_t io_space = 1u << 0;
inline constexpr std::uint16_t memory_space = 1u << 1;
inline constexpr std::uint16_t bus_master = 1u << 2;
inline constexpr std::uint16_t interrupt_disable = 1u << 10;
} // namespace command

/** @brief Capability IDs (the list from register 0x34). */
namespace capability {
inline constexpr std::uint8_t power_management = 0x01;
inline constexpr std::uint8_t msi = 0x05;
inline constexpr std::uint8_t vendor_specific = 0x09;
inline constexpr std::uint8_t pci_express = 0x10;
inline constexpr std::uint8_t msi_x = 0x11;
} // namespace capability

/** @brief Extended capability IDs (the list from register 0x100, PCI Express only). */
namespace extended_capability {
inline constexpr std::uint16_t advanced_error_reporting = 0x0001;
inline constexpr std::uint16_t access_control_services = 0x000D;
inline constexpr std::uint16_t alternative_routing_id = 0x000E;
inline constexpr std::uint16_t address_translation_services = 0x000F;
inline constexpr std::uint16_t single_root_io_virtualization = 0x0010;
} // namespace extended_capability

/** @brief Class codes (class and subclass, programming interface) drivers here match on. */
namespace class_code {
inline constexpr std::uint32_t ahci = 0x01'06'01;
inline constexpr std::uint32_t nvme = 0x01'08'02;
inline constexpr std::uint32_t host_bridge = 0x06'00;
inline constexpr std::uint32_t pci_bridge = 0x06'04;
inline constexpr std::uint32_t sdhci = 0x08'05;
inline constexpr std::uint32_t ohci = 0x0C'03'10;
inline constexpr std::uint32_t ehci = 0x0C'03'20;
inline constexpr std::uint32_t xhci = 0x0C'03'30;
} // namespace class_code

/**
 * @brief Memory-mapped configuration space (ECAM): 4 KiB per function, 1 MiB per bus.
 *
 * The window starts with bus `first_bus` at offset `base` of @p Space, as `bus-range` and `reg` in a devicetree or
 * an ACPI `MCFG` entry describe it. Accesses to other buses fail with `error::out_of_range`.
 */
template <typename Space = device_io_space> class RELOCO_POINTER ecam {
public:
  ecam(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, std::uint64_t base, std::uint8_t first_bus,
       std::uint8_t last_bus) noexcept
      : regs_(regs), base_(base), first_bus_(first_bus), last_bus_(last_bus) {}

  [[nodiscard]] std::uint8_t first_bus() const noexcept { return first_bus_; }
  [[nodiscard]] std::uint8_t last_bus() const noexcept { return last_bus_; }

private:
  friend struct io_space_traits<ecam>;

  template <typename T> [[nodiscard]] reloco::result<io_address<T, Space>> at(std::uint64_t addr) const noexcept {
    const std::uint64_t bus = addr >> 20;
    if (bus < first_bus_ || bus > last_bus_ || addr % sizeof(T) != 0)
      return reloco::unexpected(reloco::error::out_of_range);
    return io_address<T, Space>{base_ + (addr - (std::uint64_t{first_bus_} << 20))};
  }
  template <typename T> [[nodiscard]] reloco::result<T> read(std::uint64_t addr) const noexcept {
    const auto a = at<T>(addr);
    return a ? regs_.read(*a) : reloco::result<T>(reloco::unexpected(a.error()));
  }
  template <typename T> [[nodiscard]] reloco::result<void> write(std::uint64_t addr, T value) const noexcept {
    const auto a = at<T>(addr);
    return a ? regs_.write(*a, value) : reloco::result<void>(reloco::unexpected(a.error()));
  }

  io_space_ref<Space> regs_;
  std::uint64_t base_;
  std::uint8_t first_bus_;
  std::uint8_t last_bus_;
};

} // namespace structo::pci

namespace structo {

template <typename Space> struct io_space_traits<pci::ecam<Space>> {
  using backend = pci::ecam<Space>;
  static reloco::result<std::uint8_t> read8(backend &b, std::uint64_t a) noexcept {
    return b.template read<std::uint8_t>(a);
  }
  static reloco::result<std::uint16_t> read16(backend &b, std::uint64_t a) noexcept {
    return b.template read<std::uint16_t>(a);
  }
  static reloco::result<std::uint32_t> read32(backend &b, std::uint64_t a) noexcept {
    return b.template read<std::uint32_t>(a);
  }
  static reloco::result<std::uint64_t> read64(backend &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation); // Hosts need not take 64-bit config accesses.
  }
  static reloco::result<void> write8(backend &b, std::uint64_t a, std::uint8_t v) noexcept { return b.write(a, v); }
  static reloco::result<void> write16(backend &b, std::uint64_t a, std::uint16_t v) noexcept { return b.write(a, v); }
  static reloco::result<void> write32(backend &b, std::uint64_t a, std::uint32_t v) noexcept { return b.write(a, v); }
  static reloco::result<void> write64(backend &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
};

} // namespace structo
