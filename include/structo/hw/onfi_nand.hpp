// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file onfi_nand.hpp
 * @brief `structo::hw::onfi_nand<Bus>`: NAND flash with a parallel bus of 8 bits (ONFI 1.0 and later), as a raw chip
 * for `nand_bch`.
 *
 * @code
 * struct my_bus {                                         // one chip, selected
 *   void command(std::uint8_t c) noexcept;                // a byte with CLE high
 *   void address(std::uint8_t a) noexcept;                // a byte with ALE high
 *   void write(reloco::span<const std::byte> data) noexcept;
 *   void read(reloco::span<std::byte> out) noexcept;
 *   std::uint64_t now_ms() const noexcept;
 *   void relax() const noexcept;                          // called while the chip is busy
 * };
 * my_bus bus;
 * structo::hw::onfi_nand<my_bus> chip(bus);
 * RELOCO_RETURN_IF_ERROR(chip.start());                   // resets it and reads its sizes
 * structo::hw::nand_bch<structo::hw::onfi_nand<my_bus>, 4> pages(chip);
 * @endcode
 *
 * The bus keeps the times of the data sheet, also those between two steps (tADL, tWHR, tRHW, tWB). Whether the chip is
 * ready is asked over the bus, so its R/B# line is not needed. Controllers that do the correction themselves are better
 * used through a class of their own with the functions of "corrected pages" in `nand.hpp`.
 *
 * Not supported: chips without ONFI's parameter page, 16-bit buses, and more than the first die.
 */

#include <structo/hw/nand.hpp>

#include <reloco/array.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct onfi_nand_options {
  std::uint32_t read_timeout_ms = 10;
  std::uint32_t program_timeout_ms = 20;
  std::uint32_t erase_timeout_ms = 100;
};

template <typename Bus> class RELOCO_POINTER onfi_nand {
  using error = reloco::error;
  template <typename T> using result = reloco::result<T>;

public:
  explicit onfi_nand(Bus &bus RELOCO_LIFETIMEBOUND, const onfi_nand_options &opts = {}) noexcept
      : bus_(bus), opts_(opts) {}

  /** @brief `not_found` if there is no ONFI chip, `unsupported_operation` if its sizes are not. */
  [[nodiscard]] result<void> start() noexcept {
    geometry_ = {};
    bus_.command(0xFF);
    RELOCO_RETURN_IF_ERROR(finish(opts_.erase_timeout_ms));
    reloco::array<std::byte, 4> id{};
    bus_.command(0x90);
    bus_.address(0x20);
    bus_.read(id);
    if (id[0] != std::byte{'O'} || id[1] != std::byte{'N'} || id[2] != std::byte{'F'} || id[3] != std::byte{'I'}) {
      return reloco::unexpected(error::not_found);
    }
    return read_parameters();
  }

  [[nodiscard]] nand_geometry geometry() const noexcept { return geometry_; }

  [[nodiscard]] result<void> read(std::uint32_t page, std::size_t column, reloco::span<std::byte> out) noexcept {
    RELOCO_RETURN_IF_ERROR(check(page, column, out.size()));
    if (loaded_ == page) { // the chip still has it
      bus_.command(0x05);
      column_address(column);
      bus_.command(0xE0);
    } else {
      loaded_ = none;
      bus_.command(0x00);
      column_address(column);
      row_address(page);
      bus_.command(0x30);
      RELOCO_RETURN_IF_ERROR(finish(opts_.read_timeout_ms));
      bus_.command(0x00); // back from the status to the data
      loaded_ = page;
    }
    bus_.read(out);
    return {};
  }
  [[nodiscard]] result<void> program(std::uint32_t page, std::size_t column, reloco::span<const std::byte> data,
                                     reloco::span<const std::byte> more) noexcept {
    RELOCO_RETURN_IF_ERROR(check(page, column, data.size() + more.size()));
    loaded_ = none;
    bus_.command(0x80);
    column_address(column);
    row_address(page);
    bus_.write(data);
    if (!more.empty()) {
      bus_.write(more);
    }
    bus_.command(0x10);
    RELOCO_RETURN_IF_ERROR(finish(opts_.program_timeout_ms));
    return outcome();
  }
  [[nodiscard]] result<void> erase(std::uint32_t block) noexcept {
    if (block >= geometry_.blocks) {
      return reloco::unexpected(error::out_of_bounds);
    }
    loaded_ = none;
    bus_.command(0x60);
    row_address(block * geometry_.pages_per_block);
    bus_.command(0xD0);
    RELOCO_RETURN_IF_ERROR(finish(opts_.erase_timeout_ms));
    return outcome();
  }

private:
  static constexpr std::uint32_t none = 0xFFFFFFFFU;

  RELOCO_NOINLINE result<void> read_parameters() noexcept {
    bus_.command(0xEC);
    bus_.address(0x00);
    RELOCO_RETURN_IF_ERROR(finish(opts_.read_timeout_ms));
    bus_.command(0x00);
    for (int copy = 0; copy < 3; ++copy) {
      detail::onfi_parser parser;
      for (std::size_t at = 0; at < 256; at += detail::onfi_parser::piece) {
        reloco::array<std::byte, detail::onfi_parser::piece> piece{};
        bus_.read(piece);
        parser.add(piece);
      }
      const auto p = parser.finish();
      if (!p) {
        continue;
      }
      row_cycles_ = p->address_cycles & 0xFU;
      column_cycles_ = p->address_cycles >> 4U;
      if (!detail::usable(p->geometry) || row_cycles_ == 0 || row_cycles_ > 4 || column_cycles_ == 0 ||
          column_cycles_ > 2) {
        break;
      }
      geometry_ = p->geometry;
      return {};
    }
    return reloco::unexpected(error::unsupported_operation);
  }

  [[nodiscard]] result<void> check(std::uint32_t page, std::size_t column, std::size_t size) const noexcept {
    const std::size_t all = reloco::saturating_sum(geometry_.page_size, geometry_.spare_size);
    if (page >= reloco::saturating_product(geometry_.blocks, geometry_.pages_per_block) || column > all ||
        size > all - column) {
      return reloco::unexpected(error::out_of_bounds);
    }
    return {};
  }
  void column_address(std::size_t column) noexcept {
    for (unsigned i = 0; i < column_cycles_; ++i) {
      bus_.address(static_cast<std::uint8_t>(column >> (8U * i) & 0xFFU));
    }
  }
  void row_address(std::uint32_t page) noexcept {
    for (unsigned i = 0; i < row_cycles_; ++i) {
      bus_.address(static_cast<std::uint8_t>(page >> (8U * i) & 0xFFU));
    }
  }
  /** @brief Waits until the chip is ready, and keeps the last status. */
  [[nodiscard]] result<void> finish(std::uint32_t timeout_ms) noexcept {
    const std::uint64_t start = bus_.now_ms();
    bus_.command(0x70);
    for (;;) {
      const bool late = bus_.now_ms() - start > timeout_ms;
      reloco::array<std::byte, 1> s{};
      bus_.read(s);
      status_ = std::to_integer<std::uint8_t>(s[0]);
      if ((status_ & 0x40U) != 0) {
        return {};
      }
      if (late) {
        return reloco::unexpected(error::timed_out);
      }
      bus_.relax();
    }
  }
  [[nodiscard]] result<void> outcome() const noexcept {
    if ((status_ & 0x80U) == 0) {
      return reloco::unexpected(error::permission_denied); // WP# is low
    }
    return (status_ & 1U) == 0 ? result<void>() : reloco::unexpected(error::io_error);
  }

  Bus &bus_;
  onfi_nand_options opts_;
  nand_geometry geometry_{};
  std::uint32_t loaded_{none}; // the page the chip has at hand
  unsigned row_cycles_{0};
  unsigned column_cycles_{0};
  std::uint8_t status_{0};
};

} // namespace structo::hw
