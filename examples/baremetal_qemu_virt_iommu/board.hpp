// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file board.hpp
 * @brief Where QEMU's virt boards (Arm and RISC-V, 32 and 64 bits) and its Q35 PC have their PCI host and IOMMU, and
 * which driver and page tables go with them.
 */

#include "platform.hpp"

#include <structo/io_space_ref.hpp>
#include <structo/iommu/page_table.hpp>
#include <structo/mmio_space.hpp>
#include <structo/pci/config_space.hpp>
#include <structo/pci/enumerate.hpp>
#if defined(__x86_64__) || defined(__i386__)
#include <structo/arch/x86/pci_config_port.hpp>
#include <structo/iommu/vtd.hpp>
#elif defined(__riscv)
#include <structo/iommu/riscv_iommu.hpp>
#else
#include <structo/iommu/smmuv3.hpp>
#endif

#include <cstdint>

namespace board {

/** @brief The registers at @p address. */
inline structo::mmio_space_backend map(std::uint64_t address, std::uint64_t size) noexcept {
  return structo::mmio_space_backend(reinterpret_cast<volatile void *>(static_cast<std::uintptr_t>(address)),
                                     static_cast<std::size_t>(size));
}

#if defined(__x86_64__) || defined(__i386__)

inline std::uint64_t now_ms() noexcept {
  std::uint32_t low, high;
  asm volatile("rdtsc" : "=a"(low), "=d"(high));
  return ((std::uint64_t{high} << 32) | low) >> 20; // 1 GHz on QEMU's emulated CPUs
}
struct env {
  std::uint64_t now_ms() const noexcept { return board::now_ms(); }
  void barrier() const noexcept {
#if defined(__x86_64__)
    asm volatile("mfence" ::: "memory");
#else
    asm volatile("lock; addl $0, (%%esp)" ::: "memory", "cc");
#endif
  }
  void relax() const noexcept { asm volatile("pause"); }
};
using driver = structo::iommu::vtd<env>;
inline constexpr std::uint64_t iommu_base = 0xFED9'0000, iommu_size = 0x1000;
inline constexpr std::uint8_t last_bus = 255;
// start.S maps the first GiB, of which the 128 MiB of memory are only the beginning.
inline constexpr structo::pci::host_window memory_window{structo::pci::window_kind::memory32, 0x1000'0000, 0x1000'0000,
                                                         0x1000'0000};

/** The I/O ports the configuration space is behind. */
struct config_ports {};

#elif defined(__riscv)

inline std::uint64_t now_ms() noexcept { return platform::counter() / platform::ticks_per_ms; }
struct env {
  std::uint64_t now_ms() const noexcept { return board::now_ms(); }
  void barrier() const noexcept { asm volatile("fence iorw, iorw" ::: "memory"); }
  void relax() const noexcept {}
};
using driver = structo::iommu::riscv_iommu<env>;
inline constexpr std::uint64_t iommu_base = 0x0301'0000, iommu_size = 0x1000;
inline constexpr std::uint64_t ecam_base = 0x3000'0000;
inline constexpr std::uint8_t last_bus = 255;
inline constexpr structo::pci::host_window memory_window{structo::pci::window_kind::memory32, 0x4000'0000, 0x4000'0000,
                                                         0x4000'0000};

#else

inline std::uint64_t now_ms() noexcept { return platform::counter() / (platform::frequency() / 1000); }
struct env {
  std::uint64_t now_ms() const noexcept { return board::now_ms(); }
  void barrier() const noexcept { asm volatile("dsb sy" ::: "memory"); }
  void relax() const noexcept {}
};
using driver = structo::iommu::smmuv3<env>;
inline constexpr std::uint64_t iommu_base = 0x0905'0000, iommu_size = 0x2'0000;
inline constexpr std::uint64_t ecam_base = 0x3F00'0000; // with highmem=off
inline constexpr std::uint8_t last_bus = 15;
inline constexpr structo::pci::host_window memory_window{structo::pci::window_kind::memory32, 0x1000'0000, 0x1000'0000,
                                                         0x2EFF'0000};

#endif

} // namespace board

#if defined(__x86_64__) || defined(__i386__)
template <> struct structo::io_space_traits<board::config_ports> {
  template <typename T> static T in(std::uint64_t port) noexcept {
    T v;
    asm volatile("in %1, %0" : "=a"(v) : "Nd"(static_cast<std::uint16_t>(port)));
    return v;
  }
  template <typename T> static reloco::result<void> out(std::uint64_t port, T v) noexcept {
    asm volatile("out %0, %1" ::"a"(v), "Nd"(static_cast<std::uint16_t>(port)));
    return {};
  }
  using ports = board::config_ports;
  static reloco::result<std::uint8_t> read8(ports &, std::uint64_t a) noexcept { return in<std::uint8_t>(a); }
  static reloco::result<std::uint16_t> read16(ports &, std::uint64_t a) noexcept { return in<std::uint16_t>(a); }
  static reloco::result<std::uint32_t> read32(ports &, std::uint64_t a) noexcept { return in<std::uint32_t>(a); }
  static reloco::result<std::uint64_t> read64(ports &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  static reloco::result<void> write8(ports &, std::uint64_t a, std::uint8_t v) noexcept { return out(a, v); }
  static reloco::result<void> write16(ports &, std::uint64_t a, std::uint16_t v) noexcept { return out(a, v); }
  static reloco::result<void> write32(ports &, std::uint64_t a, std::uint32_t v) noexcept { return out(a, v); }
  static reloco::result<void> write64(ports &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
};
#endif

namespace board {

/** @brief The configuration space of the PCI host. */
inline structo::pci::config_ref config() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  static config_ports ports;
  static structo::arch::x86::pci_config_port<> space{structo::io_space_ref<structo::port_io_space>(ports)};
#else
  static structo::mmio_space_backend window = map(ecam_base, (std::uint64_t{last_bus} + 1) << 20);
  static structo::pci::ecam<> space(structo::io_space_ref<structo::device_io_space>(window), 0, 0, last_bus);
#endif
  return structo::pci::config_ref(space);
}

} // namespace board
