// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file function.hpp
 * @brief `structo::pci::function`: one PCI function through its configuration space -- identity, command bits,
 * capabilities, BARs, MSI and MSI-X.
 *
 * A `function` is a small value (a `config_ref` and an address) made wherever it is needed. It keeps no state, so
 * read-modify-write calls on one function (`set_command`, the MSI calls) must not race with each other.
 *
 * MSI-X in short: `find_msix()` says how many vectors there are and which BAR holds the table; map that BAR, make an
 * `msix_table` over it, write each vector's `msi_message` (`arm::gicv3_its::doorbell()` and an event ID, or
 * `riscv::imsic::msi_address()` and an identity), then `enable_msix()`.
 */

#include "config_space.hpp"

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

namespace structo::pci {

/** @brief What a BAR decodes. */
enum class bar_kind : std::uint8_t {
  none, ///< Not implemented, or the upper half of a 64-bit BAR.
  io,
  memory32,
  memory64,
};

/** @brief A decoded base address register. */
struct bar {
  bar_kind kind = bar_kind::none;
  bool prefetchable = false;
  std::uint64_t address = 0; ///< Bus address; 0 if nothing assigned one yet.
  std::uint64_t size = 0;    ///< A power of two; only `size_bar()` finds it.

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return kind != bar_kind::none; }
};

/** @brief The write a device makes to raise a message-signalled interrupt. */
struct msi_message {
  std::uint64_t address = 0;
  std::uint32_t data = 0;
};

/** @brief The MSI-X capability. */
struct msix_info {
  std::uint8_t offset = 0;    ///< Of the capability.
  std::uint16_t vectors = 0;  ///< 1-2048
  std::uint8_t table_bar = 0; ///< BAR index holding the vector table.
  std::uint32_t table_offset = 0;
  std::uint8_t pending_bar = 0; ///< BAR index holding the pending bits.
  std::uint32_t pending_offset = 0;
};

/** @brief The MSI capability. */
struct msi_info {
  std::uint8_t offset = 0;
  std::uint8_t vectors_log2 = 0; ///< The function can use `1 << vectors_log2` messages (1-32).
  bool address64 = false;
  bool maskable = false;
};

/** @brief One PCI function, reached through its segment's configuration space. */
class RELOCO_POINTER function {
public:
  function(config_ref config RELOCO_LIFETIMEBOUND, address where) noexcept : config_(config), where_(where) {}

  [[nodiscard]] pci::address where() const noexcept { return where_; }

  template <typename T> [[nodiscard]] reloco::result<T> read(std::uint32_t offset) const noexcept {
    if (offset + sizeof(T) > 0x1000)
      return reloco::unexpected(reloco::error::out_of_range);
    return config_.read(config_address<T>(where_, offset));
  }
  template <typename T> [[nodiscard]] reloco::result<void> write(std::uint32_t offset, T value) const noexcept {
    if (offset + sizeof(T) > 0x1000)
      return reloco::unexpected(reloco::error::out_of_range);
    return config_.write(config_address<T>(where_, offset), value);
  }

  /** @brief Whether a function answers here (an absent one reads as all ones). */
  [[nodiscard]] reloco::result<bool> present() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id, read<std::uint32_t>(reg::vendor_id));
    // Some bridges answer for absent devices with one half zero (Linux checks the same values).
    return id != 0xFFFF'FFFFu && id != 0 && id != 0x0000'FFFFu && id != 0xFFFF'0000u;
  }
  /** @brief Vendor ID in the low half, device ID in the high half. */
  [[nodiscard]] reloco::result<std::uint32_t> id() const noexcept { return read<std::uint32_t>(reg::vendor_id); }
  /** @brief Class, subclass and programming interface (24 bits, see `class_code`). */
  [[nodiscard]] reloco::result<std::uint32_t> class_code() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, read<std::uint32_t>(reg::class_revision));
    return v >> 8;
  }

  /** @brief Sets the command bits in @p set and clears those in @p clear (see `pci::command`). */
  [[nodiscard]] reloco::result<void> set_command(std::uint16_t set, std::uint16_t clear = 0) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t v, read<std::uint16_t>(reg::command));
    const auto next = static_cast<std::uint16_t>((v & ~clear) | set);
    return next == v ? reloco::result<void>{} : write(reg::command, next);
  }

  /** @brief Offset of the capability @p id, or nothing. A list that loops ends the search. */
  [[nodiscard]] reloco::result<reloco::optional<std::uint8_t>> find_capability(std::uint8_t id,
                                                                               std::uint8_t after = 0) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t status, read<std::uint16_t>(reg::status));
    if ((status & (1u << 4)) == 0)
      return reloco::optional<std::uint8_t>{};
    RELOCO_ASSIGN_OR_RETURN(std::uint8_t at, read<std::uint8_t>(after == 0 ? reg::capabilities : after + 1u));
    // At most 48 four-byte entries fit between 0x40 and 0xFF.
    for (int i = 0; i < 48 && (at & 0xFC) >= 0x40; ++i) {
      at &= 0xFC;
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t head, read<std::uint16_t>(at));
      if ((head & 0xFF) == 0xFF)
        break;
      if ((head & 0xFF) == id)
        return reloco::optional<std::uint8_t>(at);
      at = static_cast<std::uint8_t>(head >> 8);
    }
    return reloco::optional<std::uint8_t>{};
  }

  /** @brief Offset of the extended capability @p id, or nothing (also where only 256 bytes are reachable). */
  [[nodiscard]] reloco::result<reloco::optional<std::uint16_t>>
  find_extended_capability(std::uint16_t id) const noexcept {
    std::uint32_t at = reg::extended_capabilities;
    for (int i = 0; i < 960 && at >= reg::extended_capabilities; ++i) {
      const auto head = read<std::uint32_t>(at);
      if (!head) {
        if (head.error() == reloco::error::out_of_range)
          break;
        return reloco::unexpected(head.error());
      }
      if (*head == 0 || *head == 0xFFFF'FFFFu)
        break;
      if ((*head & 0xFFFF) == id)
        return reloco::optional<std::uint16_t>(static_cast<std::uint16_t>(at));
      at = (*head >> 20) & 0xFFC;
    }
    return reloco::optional<std::uint16_t>{};
  }

  /** @brief Decodes BAR @p index (0-5; 0-1 on a bridge) as programmed; `size` stays 0. */
  [[nodiscard]] reloco::result<bar> read_bar(unsigned index) const noexcept {
    if (index > 5)
      return reloco::unexpected(reloco::error::out_of_range);
    const std::uint32_t at = reg::bar0 + index * 4;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t low, read<std::uint32_t>(at));
    bar b;
    if ((low & 1) != 0) {
      b.kind = bar_kind::io;
      b.address = low & ~3u;
      return b;
    }
    b.kind = (low & 6) == 4 ? bar_kind::memory64 : bar_kind::memory32;
    b.prefetchable = (low & 8) != 0;
    b.address = low & ~0xFu;
    if (b.kind == bar_kind::memory64) {
      if (index == 5)
        return reloco::unexpected(reloco::error::out_of_range);
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t high, read<std::uint32_t>(at + 4));
      b.address |= std::uint64_t{high} << 32;
    }
    return b;
  }

  /**
   * @brief Decodes BAR @p index and finds its size by writing ones to it, then puts the old value back.
   *
   * The function must not be decoding or in use: clear `command::io_space | command::memory_space` first.
   * An unimplemented BAR has `bar_kind::none`.
   */
  [[nodiscard]] reloco::result<bar> size_bar(unsigned index) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(bar b, read_bar(index));
    const std::uint32_t at = reg::bar0 + index * 4;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t low, probe(at));
    if (low == 0 || low == 0xFFFF'FFFFu)
      return bar{};
    if (b.kind == bar_kind::io) {
      // Devices may leave the upper 16 bits of an I/O BAR zero.
      const std::uint32_t mask = (low & ~3u) | ((low >> 16) == 0 ? 0xFFFF'0000u : 0u);
      b.size = std::uint32_t(~mask + 1);
    } else if (b.kind == bar_kind::memory32) {
      b.size = std::uint32_t(~(low & ~0xFu) + 1);
    } else {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t high, probe(at + 4));
      b.size = ~((std::uint64_t{high} << 32) | (low & ~0xFu)) + 1;
    }
    // A size that is no power of two means the register does not behave like a BAR.
    return b.size == 0 || (b.size & (b.size - 1)) != 0 ? bar{} : b;
  }

  /** @brief Programs BAR @p index, whose kind is @p b's, with the bus address @p address. */
  [[nodiscard]] reloco::result<void> write_bar(unsigned index, const bar &b, std::uint64_t address) const noexcept {
    if (index > 5 || (b.kind == bar_kind::memory64 && index == 5) || b.kind == bar_kind::none)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (b.kind != bar_kind::memory64 && (address >> 32) != 0)
      return reloco::unexpected(reloco::error::out_of_range);
    const std::uint32_t at = reg::bar0 + index * 4;
    RELOCO_RETURN_IF_ERROR(write(at, static_cast<std::uint32_t>(address)));
    if (b.kind == bar_kind::memory64)
      return write(at + 4, static_cast<std::uint32_t>(address >> 32));
    return {};
  }

  /** @brief The MSI capability, or nothing. */
  [[nodiscard]] reloco::result<reloco::optional<msi_info>> find_msi() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const auto at, find_capability(capability::msi));
    if (!at)
      return reloco::optional<msi_info>{};
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t control, read<std::uint16_t>(*at + 2u));
    msi_info m;
    m.offset = *at;
    m.vectors_log2 = static_cast<std::uint8_t>((control >> 1) & 7);
    m.address64 = (control & (1u << 7)) != 0;
    m.maskable = (control & (1u << 8)) != 0;
    return reloco::optional<msi_info>(m);
  }

  /**
   * @brief Turns MSI on with `1 << vectors_log2` messages: the device sends @p msg with the vector number in the low
   * bits of the data, which must be zero in `msg.data`. Turns INTx off.
   */
  [[nodiscard]] reloco::result<void> enable_msi(const msi_info &m, const msi_message &msg,
                                                std::uint8_t vectors_log2 = 0) const noexcept {
    if (vectors_log2 > m.vectors_log2 || vectors_log2 > 5 || (msg.data & ((1u << vectors_log2) - 1)) != 0 ||
        (msg.address & 3) != 0 || msg.data > 0xFFFF)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (!m.address64 && (msg.address >> 32) != 0)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_RETURN_IF_ERROR(disable_msi(m));
    RELOCO_RETURN_IF_ERROR(write(m.offset + 4u, static_cast<std::uint32_t>(msg.address)));
    if (m.address64)
      RELOCO_RETURN_IF_ERROR(write(m.offset + 8u, static_cast<std::uint32_t>(msg.address >> 32)));
    RELOCO_RETURN_IF_ERROR(write(m.offset + (m.address64 ? 12u : 8u), static_cast<std::uint16_t>(msg.data)));
    if (m.maskable)
      RELOCO_RETURN_IF_ERROR(write(m.offset + (m.address64 ? 16u : 12u), std::uint32_t{0}));
    RELOCO_RETURN_IF_ERROR(set_command(command::interrupt_disable));
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t control, read<std::uint16_t>(m.offset + 2u));
    return write(m.offset + 2u, static_cast<std::uint16_t>((control & ~0x70u) | (unsigned{vectors_log2} << 4) | 1u));
  }
  [[nodiscard]] reloco::result<void> disable_msi(const msi_info &m) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t control, read<std::uint16_t>(m.offset + 2u));
    return write(m.offset + 2u, static_cast<std::uint16_t>(control & ~1u));
  }

  /** @brief The MSI-X capability, or nothing. */
  [[nodiscard]] reloco::result<reloco::optional<msix_info>> find_msix() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const auto at, find_capability(capability::msi_x));
    if (!at)
      return reloco::optional<msix_info>{};
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t control, read<std::uint16_t>(*at + 2u));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t table, read<std::uint32_t>(*at + 4u));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pending, read<std::uint32_t>(*at + 8u));
    msix_info m;
    m.offset = *at;
    m.vectors = static_cast<std::uint16_t>((control & 0x7FF) + 1);
    m.table_bar = table & 7;
    m.table_offset = table & ~7u;
    m.pending_bar = pending & 7;
    m.pending_offset = pending & ~7u;
    if (m.table_bar > 5 || m.pending_bar > 5)
      return reloco::unexpected(reloco::error::io_error);
    return reloco::optional<msix_info>(m);
  }

  /** @brief Turns MSI-X on, with every vector masked if @p mask_all, and INTx off. */
  [[nodiscard]] reloco::result<void> enable_msix(const msix_info &m, bool mask_all = false) const noexcept {
    RELOCO_RETURN_IF_ERROR(set_command(command::interrupt_disable));
    return write_msix_control(m, 0x8000u | (mask_all ? 0x4000u : 0u));
  }
  [[nodiscard]] reloco::result<void> disable_msix(const msix_info &m) const noexcept {
    return write_msix_control(m, 0);
  }

private:
  [[nodiscard]] reloco::result<std::uint32_t> probe(std::uint32_t at) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, read<std::uint32_t>(at));
    RELOCO_RETURN_IF_ERROR(write(at, 0xFFFF'FFFFu));
    const auto ones = read<std::uint32_t>(at);
    RELOCO_RETURN_IF_ERROR(write(at, old));
    return ones;
  }
  [[nodiscard]] reloco::result<void> write_msix_control(const msix_info &m, std::uint32_t bits) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t control, read<std::uint16_t>(m.offset + 2u));
    return write(m.offset + 2u, static_cast<std::uint16_t>((control & 0x3FFFu) | bits));
  }

  config_ref config_;
  pci::address where_;
};

/** @brief The MSI-X vector table of a function, in the mapped BAR `msix_info::table_bar`. */
template <typename Space = device_io_space> class RELOCO_POINTER msix_table {
public:
  /** @param table offset of the table in @p regs (`msix_info::table_offset` if @p regs is just that BAR). */
  msix_table(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, std::uint64_t table, std::uint16_t vectors) noexcept
      : regs_(regs), table_(table), vectors_(vectors) {}

  [[nodiscard]] std::uint16_t vectors() const noexcept { return vectors_; }

  /** @brief Points @p vector at @p msg and unmasks it. */
  [[nodiscard]] reloco::result<void> set(std::uint16_t vector, const msi_message &msg) const noexcept {
    if ((msg.address & 3) != 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(set_masked(vector, true));
    const std::uint64_t at = table_ + std::uint64_t{vector} * 16;
    RELOCO_RETURN_IF_ERROR(put(at, static_cast<std::uint32_t>(msg.address)));
    RELOCO_RETURN_IF_ERROR(put(at + 4, static_cast<std::uint32_t>(msg.address >> 32)));
    RELOCO_RETURN_IF_ERROR(put(at + 8, msg.data));
    return set_masked(vector, false);
  }
  /** @brief Masks or unmasks @p vector. The read back makes sure the device has seen it. */
  [[nodiscard]] reloco::result<void> set_masked(std::uint16_t vector, bool masked) const noexcept {
    if (vector >= vectors_)
      return reloco::unexpected(reloco::error::out_of_range);
    const io_address<std::uint32_t, Space> control{table_ + std::uint64_t{vector} * 16 + 12};
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.read(control));
    RELOCO_RETURN_IF_ERROR(regs_.write(control, masked ? v | 1u : v & ~1u));
    const auto seen = regs_.read(control);
    return seen ? reloco::result<void>{} : reloco::unexpected(seen.error());
  }

private:
  [[nodiscard]] reloco::result<void> put(std::uint64_t at, std::uint32_t v) const noexcept {
    return regs_.write(io_address<std::uint32_t, Space>{at}, v);
  }

  io_space_ref<Space> regs_;
  std::uint64_t table_;
  std::uint16_t vectors_;
};

} // namespace structo::pci
