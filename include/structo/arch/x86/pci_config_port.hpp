// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file pci_config_port.hpp
 * @brief `structo::arch::x86::pci_config_port<Lock>`: PCI configuration space through the legacy ports `0xCF8`
 * (address) and `0xCFC` (data), a backend for `pci::config_ref`.
 *
 * Works on every PC, before ACPI's `MCFG` table is found, but reaches only the first 256 bytes of each function
 * (`error::out_of_range` beyond). An access is two port accesses, so CPUs must not interleave them: pass a lock type
 * (`structo::sync::spin_lock`-like: `lock()`, `unlock()`) that also masks interrupts if handlers use the ports.
 * The default, `pci_config_no_lock`, is for one CPU with no such handlers.
 *
 * @code
 * structo::arch::x86::port_io_backend ports = ...;
 * structo::io_space_ref<structo::port_io_space> io(ports);
 * structo::arch::x86::pci_config_port<> legacy(io);
 * structo::pci::config_ref config(legacy);
 * @endcode
 */

#include <structo/io_space_ref.hpp>
#include <structo/pci/config_space.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>

#include <cstdint>

namespace structo::arch::x86 {

/** @brief The "lock" of a `pci_config_port` only one CPU uses. */
struct pci_config_no_lock {
  void lock() const noexcept {}
  void unlock() const noexcept {}
};

template <typename Lock = pci_config_no_lock> class RELOCO_POINTER pci_config_port {
public:
  explicit pci_config_port(io_space_ref<port_io_space> io RELOCO_LIFETIMEBOUND) noexcept : io_(io) {}

private:
  friend struct io_space_traits<pci_config_port>;

  static constexpr std::uint64_t address_port = 0xCF8;
  static constexpr std::uint64_t data_port = 0xCFC;

  // Calls f with the data port that maps the register, the address port selecting it meanwhile.
  template <typename T, typename F> reloco::result<T> select(std::uint64_t addr, F &&f) noexcept {
    const std::uint64_t reg = addr & 0xFFF;
    if (reg > 0xFF || (addr >> 28) != 0 || addr % 4 + sizeof(T) > 4)
      return reloco::unexpected(reloco::error::out_of_range);
    const auto select_word = static_cast<std::uint32_t>(0x8000'0000u | ((addr >> 12) << 8) | (reg & 0xFC));
    struct RELOCO_POINTER guard {
      Lock &l;
      explicit guard(Lock &lock RELOCO_LIFETIMEBOUND) noexcept : l(lock) { l.lock(); }
      ~guard() { l.unlock(); }
      guard(const guard &) = delete;
      guard &operator=(const guard &) = delete;
    } held(lock_);
    RELOCO_RETURN_IF_ERROR(io_.write(io_address<std::uint32_t, port_io_space>{address_port}, select_word));
    return f(io_address<T, port_io_space>{data_port + (reg & 3)});
  }
  template <typename T> reloco::result<T> read(std::uint64_t addr) noexcept {
    const auto io = io_;
    return select<T>(addr, [&](auto port) { return io.read(port); });
  }
  template <typename T> reloco::result<void> write(std::uint64_t addr, T value) noexcept {
    const auto io = io_;
    const auto r = select<T>(addr, [&](auto port) -> reloco::result<T> {
      RELOCO_RETURN_IF_ERROR(io.write(port, value));
      return value;
    });
    return r ? reloco::result<void>{} : reloco::unexpected(r.error());
  }

  io_space_ref<port_io_space> io_;
  Lock lock_{};
};

} // namespace structo::arch::x86

namespace structo {

template <typename Lock> struct io_space_traits<arch::x86::pci_config_port<Lock>> {
  using backend = arch::x86::pci_config_port<Lock>;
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
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  static reloco::result<void> write8(backend &b, std::uint64_t a, std::uint8_t v) noexcept { return b.write(a, v); }
  static reloco::result<void> write16(backend &b, std::uint64_t a, std::uint16_t v) noexcept { return b.write(a, v); }
  static reloco::result<void> write32(backend &b, std::uint64_t a, std::uint32_t v) noexcept { return b.write(a, v); }
  static reloco::result<void> write64(backend &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
};

} // namespace structo
