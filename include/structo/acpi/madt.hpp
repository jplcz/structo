// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file madt.hpp
 * @brief The CPUs and interrupt controllers of a machine, from ACPI's `APIC` table: `structo::acpi::madt`.
 *
 * @code
 * RELOCO_ASSIGN_OR_RETURN(const auto table, tables.find("APIC"));
 * RELOCO_ASSIGN_OR_RETURN(const auto madt, structo::acpi::madt::from(table));
 * auto cpus = madt.entries();
 * while (const auto cpu = cpus.next<structo::acpi::cpu>())
 *   if (cpu->enabled)
 *     start(cpu->hardware_id);          // APIC ID, MPIDR or hart ID
 * auto chips = madt.entries();
 * while (const auto chip = chips.next<structo::acpi::io_apic>())
 *   ...
 * @endcode
 *
 * | CPU | Entries |
 * |---|---|
 * | x86 | `cpu`, `io_apic`, `interrupt_override` (use `isa_interrupt()`), `local_nmi` |
 * | Arm | `cpu`, `gic_cpu`, `gic_distributor`, `gic_redistributor`, `gic_msi_frame`, `gic_its` |
 * | RISC-V | `cpu`, `riscv_cpu`, `imsic`, `aplic`, `plic` |
 */

#include <structo/acpi/tables.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::acpi {

/** @brief A CPU of any architecture. */
struct cpu {
  std::uint32_t uid = 0;         ///< By which the other tables name it.
  std::uint64_t hardware_id = 0; ///< Its APIC ID, the affinity bits of its MPIDR, or its hart ID.
  bool enabled = false;
  bool can_be_enabled = false; ///< Later: it is not there yet.

  [[nodiscard]] static reloco::optional<cpu> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    const auto make = [](std::uint32_t uid, std::uint64_t id, std::uint32_t flags, unsigned later) noexcept {
      return cpu{uid, id, (flags & 1) != 0, (flags >> later & 1) != 0};
    };
    switch (e.type) {
    case 0x00: // Firmware lists more of these than there are CPUs, with ID 0xFF.
      return f.u8(3) == 0xFF ? reloco::optional<cpu>() : make(f.u8(2), f.u8(3), f.u32(4), 1);
    case 0x09:
      return f.u32(4) == 0xFFFF'FFFF ? reloco::optional<cpu>() : make(f.u32(12), f.u32(4), f.u32(8), 1);
    case 0x0B:
      return make(f.u32(8), f.u64(68), f.u32(12), 3);
    case 0x18:
      return make(f.u32(16), f.u64(8), f.u32(4), 1);
    default:
      return reloco::nullopt;
    }
  }
};

struct io_apic {
  std::uint8_t id = 0;
  std::uint64_t address = 0;
  std::uint32_t first_interrupt = 0; ///< The global number of its first pin.

  [[nodiscard]] static reloco::optional<io_apic> from(const table_entry &e) noexcept {
    if (e.type != 0x01)
      return reloco::nullopt;
    return io_apic{e.data.u8(2), e.data.u32(4), e.data.u32(8)};
  }
};

namespace detail {
/** The interrupt flags of the MADT; what they leave open is as on the ISA bus: edges, active high. */
[[nodiscard]] constexpr interrupt_mode isa_mode(std::uint16_t flags) noexcept {
  return {(flags >> 2 & 3) == 3, (flags & 3) == 3};
}
/** Those of the GTDT. */
[[nodiscard]] constexpr interrupt_mode timer_mode(std::uint32_t flags) noexcept {
  return {(flags & 1) == 0, (flags & 2) != 0};
}
} // namespace detail

/** @brief An interrupt of the ISA bus that is not where its number says. */
struct interrupt_override {
  std::uint8_t isa = 0;
  std::uint32_t interrupt = 0; ///< The global number.
  interrupt_mode mode{};

  [[nodiscard]] static reloco::optional<interrupt_override> from(const table_entry &e) noexcept {
    if (e.type != 0x02)
      return reloco::nullopt;
    return interrupt_override{e.data.u8(3), e.data.u32(4), detail::isa_mode(e.data.u16(8))};
  }
};

/** @brief Which LINT pin of the local APICs is the NMI. */
struct local_nmi {
  std::uint32_t uid = 0; ///< Of the CPU; `all_cpus` for each of them.
  std::uint8_t lint = 0;
  interrupt_mode mode{};
  static constexpr std::uint32_t all_cpus = 0xFFFF'FFFF;

  [[nodiscard]] static reloco::optional<local_nmi> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type == 0x04)
      return local_nmi{f.u8(2) == 0xFF ? all_cpus : f.u8(2), f.u8(5), detail::isa_mode(f.u16(3))};
    if (e.type == 0x0A)
      return local_nmi{f.u32(4), f.u8(8), detail::isa_mode(f.u16(2))};
    return reloco::nullopt;
  }
};

/** @brief What an Arm CPU has of the GIC. Addresses are 0 where there is nothing. */
struct gic_cpu {
  std::uint32_t interface_number = 0;
  std::uint32_t uid = 0;
  std::uint64_t mpidr = 0;
  std::uint64_t interface = 0;     ///< GICv2's CPU interface.
  std::uint64_t virtual_cpu = 0;   ///< GICV
  std::uint64_t hypervisor = 0;    ///< GICH
  std::uint64_t redistributor = 0; ///< Of this CPU, if there is no `gic_redistributor`.
  std::uint32_t maintenance_interrupt = 0;
  std::uint32_t performance_interrupt = 0;
  std::uint32_t profiling_interrupt = 0; ///< SPE
  std::uint8_t efficiency = 0;           ///< Lower: needs less power for the same work.

  [[nodiscard]] static reloco::optional<gic_cpu> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 0x0B)
      return reloco::nullopt;
    return gic_cpu{f.u32(4),  f.u32(8),  f.u64(68), f.u64(32), f.u64(40), f.u64(48),
                   f.u64(60), f.u32(56), f.u32(20), f.u16(78), f.u8(76)};
  }
};
struct gic_distributor {
  std::uint64_t address = 0;
  std::uint8_t version = 0; ///< Of the GIC; 0: ask the hardware.

  [[nodiscard]] static reloco::optional<gic_distributor> from(const table_entry &e) noexcept {
    if (e.type != 0x0C)
      return reloco::nullopt;
    return gic_distributor{e.data.u64(8), e.data.u8(20)};
  }
};
/** @brief A range that has the redistributors of several CPUs. */
struct gic_redistributor {
  std::uint64_t address = 0;
  std::uint32_t size = 0;

  [[nodiscard]] static reloco::optional<gic_redistributor> from(const table_entry &e) noexcept {
    if (e.type != 0x0E)
      return reloco::nullopt;
    return gic_redistributor{e.data.u64(4), e.data.u32(12)};
  }
};
/** @brief GICv2m: turns MSIs into SPIs. */
struct gic_msi_frame {
  std::uint32_t id = 0;
  std::uint64_t address = 0;
  std::uint16_t first = 0, count = 0; ///< SPIs; both 0: ask the hardware.

  [[nodiscard]] static reloco::optional<gic_msi_frame> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 0x0D)
      return reloco::nullopt;
    const bool says = (f.u32(16) & 1) != 0;
    return gic_msi_frame{f.u32(4), f.u64(8), says ? f.u16(22) : std::uint16_t{0}, says ? f.u16(20) : std::uint16_t{0}};
  }
};
struct gic_its {
  std::uint32_t id = 0; ///< By which the `IORT` names it.
  std::uint64_t address = 0;

  [[nodiscard]] static reloco::optional<gic_its> from(const table_entry &e) noexcept {
    if (e.type != 0x0F)
      return reloco::nullopt;
    return gic_its{e.data.u32(4), e.data.u64(8)};
  }
};

/** @brief How a hart gets its external interrupts. */
struct riscv_cpu {
  std::uint32_t uid = 0;
  std::uint64_t hart = 0;
  std::uint8_t controller = 0;  ///< The `id` of the PLIC or APLIC it is connected to,
  std::uint16_t context = 0;    ///< and its context (PLIC) or IDC (APLIC) there.
  std::uint64_t imsic = 0;      ///< Its interrupt file for S-mode; 0: none.
  std::uint32_t imsic_size = 0; ///< With those of guests.

  [[nodiscard]] static reloco::optional<riscv_cpu> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 0x18)
      return reloco::nullopt;
    return riscv_cpu{f.u32(16), f.u64(8), f.u8(23), f.u16(20), f.u64(24), f.u32(32)};
  }
};
/** @brief What all IMSICs have in common. */
struct imsic {
  std::uint16_t interrupts = 0;       ///< Interrupt identities of S-mode.
  std::uint16_t guest_interrupts = 0; ///< Of a guest.
  std::uint8_t guest_bits = 0, hart_bits = 0, group_bits = 0, group_shift = 0;

  [[nodiscard]] static reloco::optional<imsic> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 0x19)
      return reloco::nullopt;
    return imsic{f.u16(8), f.u16(10), f.u8(12), f.u8(13), f.u8(14), f.u8(15)};
  }
};
struct aplic {
  std::uint8_t id = 0;
  std::uint64_t address = 0;
  std::uint32_t size = 0;
  std::uint16_t direct_harts = 0; ///< IDCs; 0: it sends MSIs to the IMSICs.
  std::uint16_t sources = 0;
  std::uint32_t first_interrupt = 0; ///< The global number of its first source.

  [[nodiscard]] static reloco::optional<aplic> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 0x1A)
      return reloco::nullopt;
    return aplic{f.u8(3), f.u64(24), f.u32(32), f.u16(16), f.u16(18), f.u32(20)};
  }
};
struct plic {
  std::uint8_t id = 0;
  std::uint64_t address = 0;
  std::uint32_t size = 0;
  std::uint16_t sources = 0;
  std::uint16_t max_priority = 0;
  std::uint32_t first_interrupt = 0;

  [[nodiscard]] static reloco::optional<plic> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 0x1B)
      return reloco::nullopt;
    return plic{f.u8(3), f.u64(24), f.u32(20), f.u16(12), f.u16(14), f.u32(32)};
  }
};

/** @brief See the file comment. */
class RELOCO_POINTER madt {
public:
  [[nodiscard]] static reloco::result<madt> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("APIC") || t.fields().size() < 44)
      return reloco::unexpected(reloco::error::invalid_argument);
    return madt(t);
  }

  [[nodiscard]] entry_cursor entries() const noexcept { return {table_, 44, entry_layout::type8_size8}; }

  /** @brief x86: where the local APICs are, if nobody moved them. */
  [[nodiscard]] std::uint64_t local_apic() const noexcept {
    entry_cursor c = entries();
    while (const auto e = c.next())
      if (e->type == 0x05)
        return e->data.u64(4);
    return table_.fields().u32(36);
  }
  /** @brief x86: there are two 8259 as well, which have to be masked. */
  [[nodiscard]] bool has_8259() const noexcept { return (table_.fields().u32(40) & 1) != 0; }

  /** @brief x86: the global number and the mode of an interrupt of the ISA bus. */
  [[nodiscard]] interrupt_override isa_interrupt(std::uint8_t isa) const noexcept {
    entry_cursor c = entries();
    while (const auto o = c.next<interrupt_override>())
      if (o->isa == isa)
        return *o;
    return {isa, isa, {}};
  }

private:
  explicit madt(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}
  table table_;
};

} // namespace structo::acpi
