// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file platform.hpp
 * @brief ACPI tables that say which parts a machine has and where: `structo::acpi::fadt`, `mcfg`, `hpet`, `spcr`,
 * `gtdt`, `rhct` and `tpm2_location`. Each is made from its table by `from()`.
 *
 * @code
 * RELOCO_ASSIGN_OR_RETURN(const auto table, tables.find("MCFG"));
 * RELOCO_ASSIGN_OR_RETURN(const auto mcfg, structo::acpi::mcfg::from(table));
 * for (std::size_t i = 0; i < mcfg.size(); ++i)
 *   add_pci_segment(mcfg.at(i));                           // for pci::ecam
 * @endcode
 */

#include <structo/acpi/madt.hpp>
#include <structo/acpi/tables.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::acpi {

/** @brief `FACP`: what the hardware is like, and the registers of ACPI's fixed features. */
struct fadt {
  std::uint8_t profile = 0;    ///< 1: desktop, 2: mobile, 3: workstation, 4, 5, 7: server, 6: appliance, 8: tablet
  std::uint16_t interrupt = 0; ///< Of the ACPI events (SCI).
  std::uint64_t dsdt = 0;      ///< The address of the table with the AML.
  std::uint32_t flags = 0;
  std::uint16_t x86_flags = 0, arm_flags = 0;
  generic_address reset_register{};
  std::uint8_t reset_value = 0;
  generic_address pm_timer{}; ///< Counts at 3.579545 MHz.

  /** @brief Writing `reset_value` to `reset_register` resets the machine. */
  [[nodiscard]] bool can_reset() const noexcept { return (flags & 1u << 10) != 0 && bool(reset_register); }
  /** @brief There are none of ACPI's fixed registers: no PM timer, no power button there. */
  [[nodiscard]] bool hardware_reduced() const noexcept { return (flags & 1u << 20) != 0; }
  [[nodiscard]] bool pm_timer_has_32_bits() const noexcept { return (flags & 1u << 8) != 0; }
  /** @brief x86: whether the parts of old PCs are there. */
  [[nodiscard]] bool has_8042() const noexcept { return (x86_flags & 1u << 1) != 0; }
  [[nodiscard]] bool may_have_vga() const noexcept { return (x86_flags & 1u << 2) == 0; }
  [[nodiscard]] bool has_cmos_clock() const noexcept { return (x86_flags & 1u << 5) == 0; }
  /** @brief Arm: call the firmware through `arch::arm::psci_client`, by HVC or else by SMC. */
  [[nodiscard]] bool has_psci() const noexcept { return (arm_flags & 1) != 0; }
  [[nodiscard]] bool psci_by_hvc() const noexcept { return (arm_flags & 2) != 0; }

  [[nodiscard]] static reloco::result<fadt> from(const table &t) noexcept {
    const auto &f = t.fields();
    if (!t.is("FACP") || f.size() < 112)
      return reloco::unexpected(reloco::error::invalid_argument);
    fadt a;
    a.profile = f.u8(45);
    a.interrupt = f.u16(46);
    a.dsdt = f.u64(140) != 0 ? f.u64(140) : f.u32(40);
    a.x86_flags = f.u16(109);
    a.flags = f.u32(112);
    a.reset_register = generic_address::from(f, 116);
    a.reset_value = f.u8(128);
    a.arm_flags = f.u16(129);
    a.pm_timer = generic_address::from(f, 208);
    if (!a.pm_timer && f.u32(76) != 0)
      a.pm_timer = {generic_address::space::port, 32, 3, f.u32(76)};
    return a;
  }
};

/** @brief The configuration space of some PCI Express buses, for `pci::ecam`. */
struct pci_segment {
  std::uint64_t address = 0; ///< Of bus 0, even if `first_bus` is another.
  std::uint16_t segment = 0;
  std::uint8_t first_bus = 0, last_bus = 0;

  /** @brief Where `first_bus` begins, and how much memory all of them take. */
  [[nodiscard]] std::uint64_t window() const noexcept { return address + (std::uint64_t{first_bus} << 20); }
  [[nodiscard]] std::uint64_t window_size() const noexcept {
    return last_bus < first_bus ? 0 : (std::uint64_t{last_bus} - first_bus + 1) << 20;
  }
};

/** @brief `MCFG`. */
class RELOCO_POINTER mcfg {
public:
  [[nodiscard]] static reloco::result<mcfg> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("MCFG") || t.fields().size() < 44)
      return reloco::unexpected(reloco::error::invalid_argument);
    return mcfg(t);
  }
  [[nodiscard]] std::size_t size() const noexcept { return (table_.fields().size() - 44) / 16; }
  /** @brief All zeros beyond the end. */
  [[nodiscard]] pci_segment at(std::size_t i) const noexcept {
    if (i >= size())
      return {};
    const std::size_t at = 44 + i * 16;
    const auto &f = table_.fields();
    return {f.u64(at), f.u16(at + 8), f.u8(at + 10), f.u8(at + 11)};
  }

private:
  explicit mcfg(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}
  table table_;
};

/** @brief `HPET`: the high precision event timer of a PC. */
struct hpet {
  generic_address registers{};
  std::uint16_t minimum_tick = 0;
  std::uint8_t number = 0;

  [[nodiscard]] static reloco::result<hpet> from(const table &t) noexcept {
    const auto &f = t.fields();
    if (!t.is("HPET") || f.size() < 56)
      return reloco::unexpected(reloco::error::invalid_argument);
    return hpet{generic_address::from(f, 40), f.u16(53), f.u8(52)};
  }
};

/** @brief `SPCR`: the UART that is the machine's console. */
struct spcr {
  enum class uart : std::uint8_t {
    ns16550 = 0x00,
    ns16450 = 0x01,
    pl011 = 0x03,
    sbsa_32bit = 0x0D,
    sbsa = 0x0E,
    arm_dcc = 0x0F,
    ns16550_gas = 0x12, ///< Its registers are as wide and as far apart as `registers` says.
    sbi = 0x15          ///< RISC-V's debug console extension
  };
  uart type = uart::ns16550; ///< Or another number.
  generic_address registers{};
  std::uint32_t interrupt = 0; ///< The global number, if `has_interrupt`.
  bool has_interrupt = false;
  std::uint32_t baud_rate = 0;       ///< 0: leave it as it is.
  std::uint32_t clock_frequency = 0; ///< 0: not known.

  [[nodiscard]] static reloco::result<spcr> from(const table &t) noexcept {
    const auto &f = t.fields();
    if (!t.is("SPCR") || f.size() < 76)
      return reloco::unexpected(reloco::error::invalid_argument);
    spcr c;
    c.type = static_cast<uart>(f.u8(36));
    c.registers = generic_address::from(f, 40);
    c.has_interrupt = (f.u8(52) & ~1u) != 0; // Bit 0: only one of the 8259.
    c.interrupt = f.u32(54);
    switch (f.u8(58)) {
    case 3:
      c.baud_rate = 9'600;
      break;
    case 4:
      c.baud_rate = 19'200;
      break;
    case 6:
      c.baud_rate = 57'600;
      break;
    case 7:
      c.baud_rate = 115'200;
      break;
    default:
      break;
    }
    if (t.revision() >= 3)
      c.clock_frequency = f.u32(76);
    if (t.revision() >= 4 && f.u32(80) != 0)
      c.baud_rate = f.u32(80);
    return c;
  }
};

/** @brief `GTDT`: the interrupts of the timers in Arm CPUs, by their global numbers (16 to 31 are PPIs). */
struct gtdt {
  struct timer {
    std::uint32_t interrupt = 0; ///< 0: there is none.
    interrupt_mode mode{};
    bool always_on = false; ///< It wakes the CPU from every idle state.
  };
  timer secure_physical{}, physical{}, virtual_{}, hypervisor{}, hypervisor_virtual{};

  /** @brief A timer outside the CPUs, in memory. */
  struct frame {
    std::uint8_t number = 0;
    std::uint64_t address = 0;
    timer physical{};
    bool secure = false;
  };
  struct watchdog {
    std::uint64_t refresh = 0, control = 0;
    timer interrupt{};
    bool secure = false;

    [[nodiscard]] static reloco::optional<watchdog> from(const table_entry &e) noexcept {
      const auto &f = e.data;
      if (e.type != 1)
        return reloco::nullopt;
      return watchdog{f.u64(4), f.u64(12), timer_at(f, 20), (f.u32(24) & 4) != 0};
    }
  };

  [[nodiscard]] static reloco::result<gtdt> from(const table &t) noexcept {
    const auto &f = t.fields();
    if (!t.is("GTDT") || f.size() < 80)
      return reloco::unexpected(reloco::error::invalid_argument);
    gtdt g;
    g.secure_physical = timer_at(f, 48);
    g.physical = timer_at(f, 56);
    g.virtual_ = timer_at(f, 64);
    g.hypervisor = timer_at(f, 72);
    if (t.revision() >= 3)
      g.hypervisor_virtual = timer_at(f, 96);
    return g;
  }
  /** @brief The timers and watchdogs in memory: `next<gtdt::watchdog>()`, `next<gtdt::timer_block>()`. */
  [[nodiscard]] static entry_cursor devices(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    const std::uint32_t at = t.fields().u32(92);
    return {t, at, entry_layout::type8_size16, at < 96 ? 0 : t.fields().u32(88)};
  }
  struct RELOCO_POINTER timer_block {
    std::uint64_t address = 0; ///< Of its control frame (CNTCTLBase).
    std::size_t size = 0;      ///< How many frames it has.

    [[nodiscard]] static reloco::optional<timer_block> from(table_entry e RELOCO_LIFETIMEBOUND) noexcept {
      if (e.type != 0)
        return reloco::nullopt;
      timer_block b;
      b.address = e.data.u64(4);
      b.entry_ = e.data;
      b.first_ = e.data.u32(16);
      const std::size_t room = b.first_ < e.data.size() ? (e.data.size() - b.first_) / 40 : 0;
      b.size = e.data.u32(12) < room ? e.data.u32(12) : room;
      return b;
    }
    [[nodiscard]] frame at(std::size_t i) const noexcept {
      if (i >= size)
        return {};
      const std::size_t at = first_ + i * 40;
      const std::uint32_t common = entry_.u32(at + 36);
      timer t = timer_at(entry_, at + 20);
      t.always_on = (common & 2) != 0;
      return {entry_.u8(at), entry_.u64(at + 4), t, (common & 1) != 0};
    }

  private:
    detail::fields entry_{};
    std::size_t first_ = 0;
  };

private:
  [[nodiscard]] static timer timer_at(const detail::fields &f, std::size_t at) noexcept {
    return {f.u32(at), detail::timer_mode(f.u32(at + 4)), (f.u32(at + 4) & 4) != 0};
  }
};

/** @brief `RHCT`: what RISC-V harts can do. */
class RELOCO_POINTER rhct {
public:
  [[nodiscard]] static reloco::result<rhct> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("RHCT") || t.fields().size() < 56)
      return reloco::unexpected(reloco::error::invalid_argument);
    return rhct(t);
  }
  /** @brief Of the `time` CSR, in Hz. */
  [[nodiscard]] std::uint64_t timebase_frequency() const noexcept { return table_.fields().u64(40); }

  struct RELOCO_POINTER hart {
    reloco::string_view isa{};                                    ///< Such as `rv64imafdc_zicsr_zba`.
    std::uint32_t cbom_block = 0, cbop_block = 0, cboz_block = 0; ///< Bytes, of the cache instructions; 0: none.
    std::uint8_t address_bits = 0;                                ///< Of virtual addresses: 39, 48, 57; 0: not said.
  };
  /** @brief By the CPU's `uid`. */
  [[nodiscard]] reloco::result<hart> find(std::uint32_t uid) const noexcept {
    const auto &all = table_.fields();
    entry_cursor c(table_, all.u32(52), entry_layout::type16_size16, all.u32(48));
    while (const auto e = c.next()) {
      if (e->type != 0xFFFF || e->data.u32(8) != uid)
        continue;
      hart h;
      for (std::size_t i = 0; i < e->data.u16(6); ++i)
        if (const std::size_t at = e->data.u32(12 + i * 4); at != 0)
          add(at, h);
      return h;
    }
    return reloco::unexpected(reloco::error::not_found);
  }

private:
  explicit rhct(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}
  void add(std::size_t at, hart &h) const noexcept {
    const auto &all = table_.fields();
    const auto size = [&](std::size_t from) noexcept {
      const unsigned power = all.u8(from);
      return power == 0 || power > 31 ? 0 : 1u << power;
    };
    switch (all.u16(at)) {
    case 0:
      if (at < all.size())
        h.isa = all.text(at + 8, all.u16(at + 6));
      break;
    case 1:
      h.cbom_block = size(at + 7);
      h.cbop_block = size(at + 8);
      h.cboz_block = size(at + 9);
      break;
    case 2:
      h.address_bits = all.u8(at + 7) < 3 ? static_cast<std::uint8_t>(39 + 9 * all.u8(at + 7)) : std::uint8_t{0};
      break;
    default:
      break;
    }
  }
  table table_;
};

/** @brief `TPM2`: which driver of `structo/tpm/` the TPM needs, and where the event log is. */
struct tpm2_location {
  enum class interface : std::uint32_t { fifo = 6, crb = 7, crb_smc = 11 };
  interface start = interface::fifo; ///< Or another number.
  std::uint64_t control = 0;         ///< CRB: the address of its control area, 0x40 above the registers.
  std::uint64_t log = 0;             ///< 0: the firmware has another way to say that.
  std::uint32_t log_size = 0;

  [[nodiscard]] static reloco::result<tpm2_location> from(const table &t) noexcept {
    const auto &f = t.fields();
    if (!t.is("TPM2") || f.size() < 52)
      return reloco::unexpected(reloco::error::invalid_argument);
    return tpm2_location{static_cast<interface>(f.u32(48)), f.u64(40), f.u64(68), f.u32(64)};
  }
};

} // namespace structo::acpi
