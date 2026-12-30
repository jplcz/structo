// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file pci_config_sim.hpp
 * @brief A simulated PCI hierarchy for tests: type 0/1 configuration headers with real BAR sizing and bridge
 * forwarding, behind `pci::config_ref`.
 */

#include <structo/pci/config_space.hpp>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>

#include <cstdint>

/** One simulated function: 4 KiB of registers, and which bits of each BAR (and bridge window) stick. */
struct sim_function {
  bool present = false;
  int behind = -1; ///< Index of the bridge it is behind, -1 on the root bus.
  std::uint8_t devfn = 0;
  reloco::array<std::uint8_t, 4096> regs{};
  reloco::array<std::uint32_t, 6> bar_size{};
  std::uint32_t writes_while_decoding = 0; ///< BAR writes made while the command register enabled decoding.

  std::uint32_t get(std::uint32_t at, unsigned n) const {
    std::uint32_t v = 0;
    for (unsigned i = 0; i < n; ++i)
      v |= std::uint32_t{regs[std::size_t{at} + i]} << (8 * i);
    return v;
  }
  void put(std::uint32_t at, std::uint32_t v, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
      regs[std::size_t{at} + i] = static_cast<std::uint8_t>(v >> (8 * i));
  }
  bool bridge() const { return (regs[0x0E] & 0x7F) == 1; }
};

/** A root bus with functions and bridges; accesses are routed by the bridges' bus registers as hardware does. */
struct pci_sim {
  reloco::array<sim_function, 12> functions{};
  int used = 0;

  int add(int behind, std::uint8_t dev, std::uint8_t fn, std::uint16_t vendor, std::uint16_t device,
          std::uint32_t class_code) {
    sim_function &f = functions[static_cast<std::size_t>(used)];
    f.present = true;
    f.behind = behind;
    f.devfn = static_cast<std::uint8_t>(dev * 8 + fn);
    f.put(0x00, vendor, 2);
    f.put(0x02, device, 2);
    f.put(0x08, class_code << 8, 4);
    return used++;
  }
  /** A PCI Express port: a bridge with a PCIe capability of @p port_type (4 root, 6 downstream, 5 upstream). */
  int add_bridge(int behind, std::uint8_t dev, std::uint8_t port_type) {
    const int i = add(behind, dev, 0, 0x1234, 0x0001, 0x060400);
    sim_function &f = functions[static_cast<std::size_t>(i)];
    f.regs[0x0E] = 1;
    f.regs[0x1C] = 1; // 32-bit I/O window
    f.regs[0x1D] = 1;
    f.put(0x24, 0x0001'0001, 4); // 64-bit prefetchable window
    f.put(0x06, 0x10, 2);
    f.regs[0x34] = 0x40;
    f.put(0x40, 0x10, 2);
    f.put(0x42, 0x2u | (std::uint32_t{port_type} << 4), 2);
    return i;
  }
  /** A memory BAR (@p flags 0: 32-bit, 4: 64-bit, 0xC: 64-bit prefetchable) or I/O (@p flags 1) of @p size bytes. */
  void set_bar(int i, unsigned index, std::uint32_t flags, std::uint64_t size) {
    sim_function &f = functions[static_cast<std::size_t>(i)];
    f.bar_size[index] = static_cast<std::uint32_t>(size);
    f.put(0x10 + index * 4, flags, 4);
    if ((flags & 7) == 4)
      f.bar_size[std::size_t{index} + 1] = 0xFFFF'FFFF; // The upper half: every bit sticks (sizes up to 4 GiB).
  }

  /** Bus number the function @p f is on now, or -1 when nothing routes there. */
  int bus_of(const sim_function &f) const {
    if (f.behind < 0)
      return 0;
    const sim_function &b = functions[static_cast<std::size_t>(f.behind)];
    const int up = bus_of(b);
    const int secondary = b.regs[0x19];
    return up < 0 || secondary <= up || b.regs[0x18] != up || b.regs[0x1A] < secondary ? -1 : secondary;
  }
  reloco::optional<sim_function &> at(std::uint64_t addr) RELOCO_LIFETIMEBOUND {
    const int bus = static_cast<int>(addr >> 20);
    for (std::size_t i = 0; i < functions.size(); ++i)
      if (functions[i].present && functions[i].devfn == ((addr >> 12) & 0xFF) && bus_of(functions[i]) == bus)
        return functions[i];
    return reloco::nullopt;
  }

  std::uint32_t read(std::uint64_t addr, unsigned n) {
    const auto f = at(addr);
    return !f ? 0xFFFF'FFFFu : f->get(static_cast<std::uint32_t>(addr & 0xFFF), n);
  }
  void write(std::uint64_t addr, std::uint32_t v, unsigned n) {
    auto f = at(addr);
    if (!f)
      return;
    const auto reg = static_cast<std::uint32_t>(addr & 0xFFF);
    if (reg < 0x04 || (reg >= 0x06 && reg < 0x0C) || reg == 0x0E)
      return; // read-only
    if (reg >= 0x10 && reg < (f->bridge() ? 0x18u : 0x28u) && n == 4) {
      if ((f->regs[4] & 3) != 0)
        ++f->writes_while_decoding;
      const unsigned index = (reg - 0x10) / 4;
      const std::uint32_t size = f->bar_size[index];
      if (size == 0)
        return;
      if (size == 0xFFFF'FFFF) {
        f->put(reg, v, 4);
        return;
      }
      const std::uint32_t flag_mask = (f->regs[reg] & 1) != 0 ? 3u : 0xFu;
      f->put(reg, (v & ~(size - 1) & ~flag_mask) | (f->regs[reg] & flag_mask), 4);
      return;
    }
    if (f->bridge() && reg == 0x1C) {
      f->put(0x1C, (v & 0xF0F0) | 0x0101, 2);
      return;
    }
    if (f->bridge() && (reg == 0x20 || reg == 0x24)) {
      f->put(reg, (v & 0xFFF0'FFF0) | (reg == 0x24 ? 0x0001'0001u : 0u), 4);
      return;
    }
    f->put(reg, v, n);
  }
};

template <> struct structo::io_space_traits<pci_sim> {
  static reloco::result<std::uint8_t> read8(pci_sim &s, std::uint64_t a) noexcept {
    return static_cast<std::uint8_t>(s.read(a, 1));
  }
  static reloco::result<std::uint16_t> read16(pci_sim &s, std::uint64_t a) noexcept {
    return static_cast<std::uint16_t>(s.read(a, 2));
  }
  static reloco::result<std::uint32_t> read32(pci_sim &s, std::uint64_t a) noexcept { return s.read(a, 4); }
  static reloco::result<std::uint64_t> read64(pci_sim &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  static reloco::result<void> write8(pci_sim &s, std::uint64_t a, std::uint8_t v) noexcept {
    s.write(a, v, 1);
    return {};
  }
  static reloco::result<void> write16(pci_sim &s, std::uint64_t a, std::uint16_t v) noexcept {
    s.write(a, v, 2);
    return {};
  }
  static reloco::result<void> write32(pci_sim &s, std::uint64_t a, std::uint32_t v) noexcept {
    s.write(a, v, 4);
    return {};
  }
  static reloco::result<void> write64(pci_sim &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
};
