// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tables.hpp
 * @brief `structo::acpi::table_set<Map>`: finds the ACPI tables that the firmware left in memory, for kernels and boot
 * loaders without an AML interpreter.
 *
 * @code
 * // The firmware says where the first table is: UEFI's configuration table (`boot::acpi_20_table_guid`), Limine,
 * // Multiboot, Linux's boot_params; or look for it in a PC's BIOS area with find_rsdp().
 * RELOCO_ASSIGN_OR_RETURN(const auto tables, structo::acpi::table_set<my_map>::open(map, rsdp_address));
 * RELOCO_ASSIGN_OR_RETURN(const auto table, tables.find("APIC"));
 * RELOCO_ASSIGN_OR_RETURN(const auto madt, structo::acpi::madt::from(table));                  // see madt.hpp
 * @endcode
 *
 * `Map` makes physical memory readable: `result<span<const std::byte>> map(std::uint64_t address, std::size_t size)
 * const noexcept`, which has to stay valid for as long as the tables are used. `identity_map` does it where the
 * firmware's memory is mapped as it is.
 *
 * | Header | Tables |
 * |---|---|
 * | `madt.hpp` | `APIC`: CPUs and interrupt controllers |
 * | `platform.hpp` | `FACP`, `MCFG`, `HPET`, `SPCR`, `GTDT`, `RHCT`, `TPM2`: the parts of the machine |
 * | `topology.hpp` | `SRAT`, `SLIT`, `PPTT`: which CPUs and memory are near each other |
 * | `iommu.hpp` | `DMAR`, `IORT`, `RIMT`: IOMMUs and what is behind them |
 *
 * Lengths and checksums are checked, so broken tables lead to errors and not to reads beyond them. A field that a table
 * is too old for reads as 0. What needs AML is not here: power off (`_S5`), the interrupts of PCI slots (`_PRT`),
 * batteries, buttons, and devices that no table lists.
 */

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::acpi {

/** @brief Tables longer than this are taken for broken. */
inline constexpr std::size_t max_table_size = std::size_t{16} << 20;

namespace detail {

/** Little-endian fields at any alignment; 0 beyond the end. */
class RELOCO_POINTER fields {
public:
  constexpr fields() noexcept = default;
  explicit fields(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept : bytes_(bytes) {}

  [[nodiscard]] std::uint8_t u8(std::size_t at) const noexcept { return static_cast<std::uint8_t>(get(at, 1)); }
  [[nodiscard]] std::uint16_t u16(std::size_t at) const noexcept { return static_cast<std::uint16_t>(get(at, 2)); }
  [[nodiscard]] std::uint32_t u32(std::size_t at) const noexcept { return static_cast<std::uint32_t>(get(at, 4)); }
  [[nodiscard]] std::uint64_t u64(std::size_t at) const noexcept { return get(at, 8); }
  [[nodiscard]] std::size_t size() const noexcept { return bytes_.size(); }
  /** The bytes from @p at on, at most @p size of them. */
  [[nodiscard]] reloco::span<const std::byte> bytes(std::size_t at, std::size_t size = ~std::size_t{0}) const noexcept {
    if (at >= bytes_.size())
      return {};
    const std::size_t left = bytes_.size() - at;
    return bytes_.subspan(at, size < left ? size : left);
  }
  /** Text of up to @p size bytes, without zeros or spaces at its end. */
  [[nodiscard]] reloco::string_view text(std::size_t at, std::size_t size) const noexcept {
    const auto b = bytes(at, size);
    std::size_t n = 0;
    while (n < b.size() && b[n] != std::byte{0})
      ++n;
    while (n > 0 && b[n - 1] == std::byte{' '})
      --n;
    return reloco::string_view::from_bytes(b.first(n));
  }

private:
  [[nodiscard]] std::uint64_t get(std::size_t at, std::size_t n) const noexcept {
    if (at > bytes_.size() || bytes_.size() - at < n)
      return 0;
    std::uint64_t v = 0;
    for (std::size_t i = n; i-- > 0;)
      v = (v << 8) | std::to_integer<std::uint64_t>(bytes_[at + i]);
    return v;
  }
  reloco::span<const std::byte> bytes_{};
};

/** All bytes added up make 0. */
[[nodiscard]] inline bool sums_up(reloco::span<const std::byte> bytes) noexcept {
  unsigned sum = 0;
  for (const std::byte b : bytes)
    sum += std::to_integer<unsigned>(b);
  return (sum & 0xFF) == 0;
}

[[nodiscard]] constexpr std::uint32_t signature(reloco::string_view name) noexcept {
  std::uint32_t v = 0;
  for (std::size_t i = name.size() < 4 ? name.size() : 4; i-- > 0;)
    v = (v << 8) | static_cast<unsigned char>(name[i]);
  return v;
}

} // namespace detail

/** @brief Physical memory as it is, where the firmware's tables are mapped at their physical addresses. */
class identity_map {
public:
  RELOCO_UNSAFE("all addresses in the firmware's tables must be mapped 1:1, readable, and stay that way")
  constexpr identity_map() noexcept {}

  [[nodiscard]] reloco::result<reloco::span<const std::byte>> map(std::uint64_t address,
                                                                  std::size_t size) const noexcept {
    const auto at = static_cast<std::uintptr_t>(address);
    if (at == 0 || at != address || ~at < size)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_UNSAFE("the constructor's caller has promised that it is mapped") {
      return reloco::span<const std::byte>(reinterpret_cast<const std::byte *>(at), size);
    }
  }
};

/** @brief Where a register is (ACPI's "generic address structure"). */
struct generic_address {
  enum class space : std::uint8_t { memory = 0, port = 1, pci_config = 2 };
  space where = space::memory; ///< Or another number.
  std::uint8_t bits = 0;       ///< Of the register.
  std::uint8_t access = 0;     ///< 1: bytes, 2: 16 bits, 3: 32 bits, 4: 64 bits, 0: not said.
  std::uint64_t address = 0;   ///< 0: there is none.

  [[nodiscard]] explicit operator bool() const noexcept { return address != 0; }
  [[nodiscard]] static generic_address from(const detail::fields &f, std::size_t at) noexcept {
    return {static_cast<space>(f.u8(at)), f.u8(at + 1), f.u8(at + 3), f.u64(at + 4)};
  }
};

/** @brief How an interrupt line works. */
struct interrupt_mode {
  bool level = false;
  bool active_low = false;
};

/** @brief One table, header included, whose length and checksum are right. */
class RELOCO_POINTER table {
public:
  static constexpr std::size_t header_size = 36;

  /** @brief @p bytes is the table and may go beyond its end. */
  [[nodiscard]] static reloco::result<table> parse(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept {
    const std::size_t size = detail::fields(bytes).u32(4);
    if (size < header_size || size > bytes.size())
      return reloco::unexpected(reloco::error::out_of_bounds);
    if (!detail::sums_up(bytes.first(size)))
      return reloco::unexpected(reloco::error::io_error);
    return table(bytes.first(size));
  }

  [[nodiscard]] bool is(reloco::string_view signature) const noexcept {
    return fields_.u32(0) == detail::signature(signature);
  }
  [[nodiscard]] reloco::string_view signature() const noexcept { return fields_.text(0, 4); }
  [[nodiscard]] std::uint8_t revision() const noexcept { return fields_.u8(8); }
  [[nodiscard]] reloco::string_view oem() const noexcept { return fields_.text(10, 6); }
  [[nodiscard]] reloco::string_view oem_table() const noexcept { return fields_.text(16, 8); }
  /** @brief All of it, for tables that are not known here. */
  [[nodiscard]] reloco::span<const std::byte> bytes() const noexcept { return fields_.bytes(0); }
  [[nodiscard]] const detail::fields &fields() const noexcept RELOCO_LIFETIMEBOUND { return fields_; }

private:
  explicit table(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept : fields_(bytes) {}
  detail::fields fields_;
};

/** @brief How the entries of a table begin. */
enum class entry_layout : std::uint8_t {
  type8_size8,   ///< `APIC`, `SRAT`, `PPTT`
  type8_size16,  ///< `GTDT`, `IORT`
  type16_size16, ///< `DMAR`, `RHCT`
  rimt           ///< a type, a revision and a 16-bit size
};

/** @brief One entry of a table. */
struct RELOCO_POINTER table_entry {
  std::uint16_t type = 0;
  std::size_t offset = 0; ///< In the table, by which other entries refer to it.
  detail::fields data{};  ///< With the type and size.
};

/**
 * @brief The entries of a table, one after the other. Entry types here have a `from(const table_entry &)`:
 *
 * @code
 * auto entries = madt.entries();
 * while (const auto cpu = entries.next<structo::acpi::cpu>())
 *   ...
 * @endcode
 */
class RELOCO_POINTER entry_cursor {
public:
  /** @param at Where the first one is. @param count How many there are, if the table says that. */
  entry_cursor(const table &t RELOCO_LIFETIMEBOUND, std::size_t at, entry_layout layout,
               std::size_t count = ~std::size_t{0}) noexcept
      : entry_cursor(t.fields(), at, layout, count) {}
  entry_cursor(detail::fields all RELOCO_LIFETIMEBOUND, std::size_t at, entry_layout layout,
               std::size_t count = ~std::size_t{0}) noexcept
      : all_(all), at_(at), left_(count), layout_(layout) {}

  /** @brief The next entry of any kind; nothing after the last one, or after one whose size is wrong. */
  [[nodiscard]] reloco::optional<table_entry> next() noexcept {
    if (left_ == 0 || at_ >= all_.size())
      return reloco::nullopt;
    const bool wide = layout_ == entry_layout::type16_size16;
    const std::size_t size = layout_ == entry_layout::type8_size8    ? all_.u8(at_ + 1)
                             : layout_ == entry_layout::type8_size16 ? all_.u16(at_ + 1)
                                                                     : all_.u16(at_ + 2);
    if (size < 4 || size > all_.size() - at_) {
      left_ = 0;
      broken_ = true;
      return reloco::nullopt;
    }
    table_entry e{wide ? all_.u16(at_) : std::uint16_t{all_.u8(at_)}, at_, detail::fields(all_.bytes(at_, size))};
    at_ += size;
    --left_;
    return e;
  }
  /** @brief The next one that is an `Entry`. */
  template <typename Entry> [[nodiscard]] reloco::optional<Entry> next() noexcept {
    while (const auto e = next())
      if (auto found = Entry::from(*e))
        return found;
    return reloco::nullopt;
  }
  /** @brief How many are left of a kind. */
  template <typename Entry> [[nodiscard]] std::size_t count() const noexcept {
    entry_cursor c = *this;
    std::size_t n = 0;
    while (c.next<Entry>())
      ++n;
    return n;
  }
  /** @brief An entry had a size that cannot be: there may have been more after it. */
  [[nodiscard]] bool broken() const noexcept { return broken_; }

private:
  detail::fields all_;
  std::size_t at_;
  std::size_t left_;
  entry_layout layout_;
  bool broken_ = false;
};

/**
 * @brief Looks for the first table's address in the BIOS area of a PC that does not start through UEFI.
 * @param area Physical memory from @p address on: `0xE0000` to `0xFFFFF`, and the first KiB of the EBDA, whose segment
 * is the 16-bit number at `0x40E`.
 */
[[nodiscard]] inline reloco::result<std::uint64_t> find_rsdp(reloco::span<const std::byte> area,
                                                             std::uint64_t address) noexcept {
  const detail::fields f(area);
  for (std::size_t at = (16 - address % 16) % 16; at + 20 <= area.size(); at += 16)
    if (f.u32(at) == detail::signature("RSD ") && f.u32(at + 4) == detail::signature("PTR ") &&
        detail::sums_up(area.subspan(at, 20)))
      return address + at;
  return reloco::unexpected(reloco::error::not_found);
}

/** @brief See the file comment. */
template <typename Map = identity_map> class RELOCO_POINTER table_set {
public:
  /** @brief @p rsdp is the address of the "root system description pointer". */
  [[nodiscard]] static reloco::result<table_set> open(const Map &map RELOCO_LIFETIMEBOUND,
                                                      std::uint64_t rsdp) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const auto first, map.map(rsdp, 20));
    const detail::fields f(first);
    if (f.u32(0) != detail::signature("RSD ") || f.u32(4) != detail::signature("PTR ") || !detail::sums_up(first))
      return reloco::unexpected(reloco::error::invalid_argument);
    if (f.u8(15) >= 2) {
      RELOCO_ASSIGN_OR_RETURN(const auto all, map.map(rsdp, 36));
      const std::uint64_t xsdt = detail::fields(all).u64(24);
      if (!detail::sums_up(all))
        return reloco::unexpected(reloco::error::io_error);
      if (xsdt != 0) {
        RELOCO_ASSIGN_OR_RETURN(const table root, load(map, xsdt));
        return table_set(map, root, 8);
      }
    }
    RELOCO_ASSIGN_OR_RETURN(const table root, load(map, f.u32(16)));
    return table_set(map, root, 4);
  }

  /** @brief How many tables there are. The `DSDT` is not among them: the `FACP` has its address. */
  [[nodiscard]] std::size_t size() const noexcept { return (root_.fields().size() - table::header_size) / entry_size_; }
  [[nodiscard]] reloco::result<table> at(std::size_t i) const noexcept {
    if (i >= size())
      return reloco::unexpected(reloco::error::out_of_bounds);
    return load(map_, address(i));
  }
  /** @brief The table with these four letters; the one after @p skip others, for those that may be there repeatedly. */
  [[nodiscard]] reloco::result<table> find(reloco::string_view signature, std::size_t skip = 0) const noexcept {
    for (std::size_t i = 0; i < size(); ++i) {
      const auto head = map_.map(address(i), table::header_size);
      if (!head || detail::fields(*head).u32(0) != detail::signature(signature))
        continue;
      if (skip-- == 0)
        return load(map_, address(i));
    }
    return reloco::unexpected(reloco::error::not_found);
  }
  /** @brief A table by its address, such as the `DSDT`. */
  [[nodiscard]] reloco::result<table> load(std::uint64_t address) const noexcept { return load(map_, address); }

private:
  table_set(const Map &map RELOCO_LIFETIMEBOUND, const table &root, std::size_t entry_size) noexcept
      : map_(map), root_(root), entry_size_(entry_size) {}

  [[nodiscard]] static reloco::result<table> load(const Map &map RELOCO_LIFETIMEBOUND, std::uint64_t address) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const auto head, map.map(address, table::header_size));
    const std::size_t size = detail::fields(head).u32(4);
    if (size < table::header_size || size > max_table_size)
      return reloco::unexpected(reloco::error::out_of_bounds);
    RELOCO_ASSIGN_OR_RETURN(const auto all, map.map(address, size));
    return table::parse(all);
  }
  [[nodiscard]] std::uint64_t address(std::size_t i) const noexcept {
    const std::size_t at = table::header_size + i * entry_size_;
    return entry_size_ == 8 ? root_.fields().u64(at) : root_.fields().u32(at);
  }

  const Map &map_;
  table root_;
  std::size_t entry_size_;
};

} // namespace structo::acpi
