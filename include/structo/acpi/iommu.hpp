// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file iommu.hpp
 * @brief IOMMUs and what is behind them, from ACPI: `structo::acpi::dmar` (Intel VT-d), `iort` (Arm SMMU and GIC ITS)
 * and `rimt` (RISC-V IOMMU). For the drivers in `structo/iommu/`.
 *
 * @code
 * RELOCO_ASSIGN_OR_RETURN(const auto iort, structo::acpi::iort::from(table));
 * if (const auto stream = iort.smmu_of(segment, requester_id))
 *   attach(stream->address, stream->id);                           // the SMMU, and the device's stream ID
 * @endcode
 */

#include <structo/acpi/tables.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::acpi {

// ---- DMAR ----

/** @brief A device, or a bridge and all behind it, that something in the `DMAR` is about. */
struct RELOCO_POINTER device_scope {
  enum class kind : std::uint8_t { device = 1, bridge = 2, io_apic = 3, hpet = 4, acpi_device = 5 };
  kind type = kind::device;
  std::uint8_t id = 0;  ///< Of the I/O APIC or HPET.
  std::uint8_t bus = 0; ///< Where the path begins.
  /** @brief Device and function number, two bytes for each bridge on the way and at last the device. */
  reloco::span<const std::byte> path{};

  /** @brief The Requester ID, if there is no bridge on the way: else read the buses of the bridges. */
  [[nodiscard]] reloco::optional<std::uint16_t> requester() const noexcept {
    if (path.size() != 2)
      return reloco::nullopt;
    return static_cast<std::uint16_t>(static_cast<unsigned>(bus) << 8 |
                                      (std::to_integer<unsigned>(path[0]) & 0x1F) << 3 |
                                      (std::to_integer<unsigned>(path[1]) & 7));
  }
  [[nodiscard]] static reloco::optional<device_scope> from(table_entry e RELOCO_LIFETIMEBOUND) noexcept {
    const auto &f = e.data;
    const std::size_t path = f.size() > 6 ? (f.size() - 6) & ~std::size_t{1} : 0;
    return device_scope{static_cast<kind>(e.type), f.u8(4), f.u8(5), f.bytes(6, path)};
  }
};

/** @brief One VT-d unit. */
struct RELOCO_POINTER vtd_unit {
  std::uint64_t address = 0;
  std::uint32_t size = 0;
  std::uint16_t segment = 0;
  bool all_others = false; ///< It has all devices of the segment that no other unit lists.
  entry_cursor devices;    ///< `next<device_scope>()`

  [[nodiscard]] static reloco::optional<vtd_unit> from(table_entry e RELOCO_LIFETIMEBOUND) noexcept {
    const auto &f = e.data;
    if (e.type != 0)
      return reloco::nullopt;
    return vtd_unit{f.u64(8), 0x1000u << (f.u8(5) & 0xF), f.u16(6), (f.u8(4) & 1) != 0,
                    entry_cursor(f, 16, entry_layout::type8_size8)};
  }
};

/** @brief Memory that devices of the firmware use all the time (`RMRR`): map it, at its address, for them. */
struct RELOCO_POINTER vtd_reserved_memory {
  std::uint64_t base = 0, last = 0;
  std::uint16_t segment = 0;
  entry_cursor devices;

  [[nodiscard]] static reloco::optional<vtd_reserved_memory> from(table_entry e RELOCO_LIFETIMEBOUND) noexcept {
    const auto &f = e.data;
    if (e.type != 1)
      return reloco::nullopt;
    return vtd_reserved_memory{f.u64(8), f.u64(16), f.u16(6), entry_cursor(f, 24, entry_layout::type8_size8)};
  }
};

/** @brief `DMAR`, of Intel's PCs: `next<vtd_unit>()`, `next<vtd_reserved_memory>()`. */
class RELOCO_POINTER dmar {
public:
  [[nodiscard]] static reloco::result<dmar> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("DMAR") || t.fields().size() < 48)
      return reloco::unexpected(reloco::error::invalid_argument);
    return dmar(t);
  }
  /** @brief For `iommu::vtd_options::host_address_bits`. */
  [[nodiscard]] std::uint8_t host_address_bits() const noexcept {
    return static_cast<std::uint8_t>(table_.fields().u8(36) + 1);
  }
  [[nodiscard]] bool can_remap_interrupts() const noexcept { return (table_.fields().u8(37) & 1) != 0; }
  [[nodiscard]] bool must_not_use_x2apic() const noexcept { return (table_.fields().u8(37) & 2) != 0; }
  [[nodiscard]] entry_cursor entries() const noexcept { return {table_, 48, entry_layout::type16_size16}; }

private:
  explicit dmar(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}
  table table_;
};

// ---- IORT ----

/** @brief An SMMUv3. */
struct smmu_v3 {
  std::uint64_t address = 0;
  bool coherent = false; ///< It sees the CPUs' caches when it reads its tables.
  std::uint32_t event_interrupt = 0, request_interrupt = 0, error_interrupt = 0, sync_interrupt = 0; ///< 0: by MSI

  [[nodiscard]] static reloco::optional<smmu_v3> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 4)
      return reloco::nullopt;
    return smmu_v3{f.u64(16), (f.u32(24) & 1) != 0, f.u32(44), f.u32(48), f.u32(52), f.u32(56)};
  }
};

/** @brief `IORT`, of Arm machines: which SMMU and which ITS a device goes through, and by which ID. */
class RELOCO_POINTER iort {
public:
  /** @brief An IOMMU, or an ITS, and the device's number there. */
  struct route {
    std::uint64_t address = 0; ///< SMMU
    std::uint32_t its = 0;     ///< The `id` of the `gic_its`.
    std::uint32_t id = 0;      ///< The stream ID, or the ITS's DeviceID.
  };

  [[nodiscard]] static reloco::result<iort> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("IORT") || t.fields().size() < 48)
      return reloco::unexpected(reloco::error::invalid_argument);
    return iort(t);
  }
  [[nodiscard]] entry_cursor entries() const noexcept {
    return {table_, table_.fields().u32(40), entry_layout::type8_size16, table_.fields().u32(36)};
  }

  /** @brief The SMMU of a PCI device; `not_found` if there is none on its way. */
  [[nodiscard]] reloco::result<route> smmu_of(std::uint16_t segment, std::uint16_t requester) const noexcept {
    return follow(root(segment), requester, true);
  }
  /** @brief The ITS that takes the MSIs of a PCI device. */
  [[nodiscard]] reloco::result<route> its_of(std::uint16_t segment, std::uint16_t requester) const noexcept {
    return follow(root(segment), requester, false);
  }
  /** @brief The same for a device that is not on a PCI bus, by its ACPI path (`\_SB_.MMC0`) and its own number. */
  [[nodiscard]] reloco::result<route> smmu_of(reloco::string_view device, std::uint32_t id = 0) const noexcept {
    return follow(named(device), id, true);
  }
  [[nodiscard]] reloco::result<route> its_of(reloco::string_view device, std::uint32_t id = 0) const noexcept {
    return follow(named(device), id, false);
  }

private:
  enum : std::uint16_t { its_group = 0, named_component = 1, root_complex = 2, smmu_1_or_2 = 3, smmu_3 = 4 };
  explicit iort(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}

  /** The offsets of nodes; 0: there is none. */
  [[nodiscard]] std::size_t root(std::uint16_t segment) const noexcept {
    entry_cursor c = entries();
    while (const auto e = c.next())
      if (e->type == root_complex && e->data.u32(28) == segment)
        return e->offset;
    return 0;
  }
  [[nodiscard]] std::size_t named(reloco::string_view device) const noexcept {
    entry_cursor c = entries();
    while (const auto e = c.next())
      if (e->type == named_component && e->data.text(29, e->data.size()) == device)
        return e->offset;
    return 0;
  }
  [[nodiscard]] reloco::result<route> follow(std::size_t at, std::uint32_t id, bool to_smmu) const noexcept {
    const auto &f = table_.fields();
    for (int steps = 0; at != 0 && steps < 8; ++steps) {
      std::size_t next = 0;
      for (std::size_t i = 0, m = at + f.u32(at + 12); i < f.u32(at + 8) && m < f.size(); ++i, m += 20) {
        const std::uint32_t first = f.u32(m), more = f.u32(m + 4); // One less than there are.
        if ((f.u32(m + 16) & 1) != 0) { // One ID for the node itself, not for those of its devices.
          if (f.u8(at) == smmu_3 || f.u8(at) == smmu_1_or_2)
            continue;
          id = f.u32(m + 8);
        } else if (id < first || id - first > more) {
          continue;
        } else {
          id = f.u32(m + 8) + (id - first);
        }
        next = f.u32(m + 12);
        break;
      }
      if (next == 0 || next >= f.size())
        break;
      const std::uint8_t type = f.u8(next);
      if (to_smmu && (type == smmu_3 || type == smmu_1_or_2))
        return route{f.u64(next + 16), 0, id};
      if (!to_smmu && type == its_group)
        return route{0, f.u32(next + 20), id};
      at = next;
    }
    return reloco::unexpected(reloco::error::not_found);
  }
  table table_;
};

// ---- RIMT ----

/** @brief A RISC-V IOMMU: in memory, or a PCI device. */
struct riscv_iommu_location {
  std::uint64_t address = 0; ///< 0: it is the PCI device
  std::uint16_t segment = 0, requester = 0;
  std::size_t offset = 0; ///< Of its node.

  [[nodiscard]] static reloco::optional<riscv_iommu_location> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    if (e.type != 0)
      return reloco::nullopt;
    const bool pci = (f.u32(24) & 1) != 0;
    return riscv_iommu_location{pci ? 0 : f.u64(16), f.u16(32), f.u16(34), e.offset};
  }
};

/** @brief `RIMT`, of RISC-V machines: which IOMMU a device goes through, and its device ID there. */
class RELOCO_POINTER rimt {
public:
  struct route {
    riscv_iommu_location iommu{};
    std::uint32_t id = 0;
  };

  [[nodiscard]] static reloco::result<rimt> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("RIMT") || t.fields().size() < 48)
      return reloco::unexpected(reloco::error::invalid_argument);
    return rimt(t);
  }
  [[nodiscard]] entry_cursor entries() const noexcept {
    return {table_, table_.fields().u32(40), entry_layout::rimt, table_.fields().u32(36)};
  }
  /** @brief The IOMMU of a PCI device; `not_found` if there is none on its way. */
  [[nodiscard]] reloco::result<route> iommu_of(std::uint16_t segment, std::uint16_t requester) const noexcept {
    entry_cursor c = entries();
    while (const auto e = c.next())
      if (e->type == 1 && e->data.u16(14) == segment)
        return map(e->data, e->data.u16(16), e->data.u16(18), requester);
    return reloco::unexpected(reloco::error::not_found);
  }
  /** @brief The same for a device that is not on a PCI bus, by its ACPI path and its own number. */
  [[nodiscard]] reloco::result<route> iommu_of(reloco::string_view device, std::uint32_t id = 0) const noexcept {
    entry_cursor c = entries();
    while (const auto e = c.next())
      if (e->type == 2 && e->data.text(12, e->data.size()) == device)
        return map(e->data, e->data.u16(8), e->data.u16(10), id);
    return reloco::unexpected(reloco::error::not_found);
  }

private:
  explicit rimt(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}

  [[nodiscard]] reloco::result<route> map(const detail::fields &f, std::size_t at, std::size_t count,
                                          std::uint32_t id) const noexcept {
    for (std::size_t i = 0; i < count; ++i, at += 20) {
      const std::uint32_t first = f.u32(at);
      if (id < first || id - first >= f.u32(at + 4))
        continue;
      entry_cursor c = entries();
      while (const auto iommu = c.next<riscv_iommu_location>())
        if (iommu->offset == f.u32(at + 12))
          return route{*iommu, f.u32(at + 8) + (id - first)};
    }
    return reloco::unexpected(reloco::error::not_found);
  }
  table table_;
};

} // namespace structo::acpi
