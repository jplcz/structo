// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file mmc_host.hpp
 * @brief What `mmc_card` and the controller of an SD card or eMMC tell each other: commands, responses, and how the bus
 * is driven.
 *
 * `sdhci.hpp` has the controller most SoCs and PCs have. Another one is a class with
 * @code
 *   std::uint32_t voltages() const noexcept;      // bits 7 to 23, as in the card's OCR: 1 << 20 is 3.2 to 3.3 V
 *   unsigned max_width() const noexcept;          // data lines: 1, 4 or 8
 *   bool high_speed() const noexcept;             // whether it can do more than 26 MHz
 *   std::size_t max_transfer() const noexcept;    // the most bytes of one command, a multiple of 512
 *   bool write_protected() const noexcept;        // the switch of an SD card
 *   reloco::result<void> set_bus(const structo::hw::mmc_bus &) const noexcept;
 *   // Waits for the end of the command, of its data, and of the card's busy signal if the reply has one.
 *   reloco::result<structo::hw::mmc_response> execute(const structo::hw::mmc_command &) const noexcept;
 * @endcode
 * `execute` fails with `error::timed_out` if the card does not answer. If the reply to a command with data is an R1
 * with an error, no data comes: it then fails with what `mmc_check_status()` says. It must be usable again after any
 * error.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

enum class mmc_reply : std::uint8_t {
  none,
  r1,      ///< 48 bits; also R6 and R7.
  r1_busy, ///< The same, then the card is busy for a while.
  r2,      ///< 136 bits.
  r3,      ///< 48 bits without a checksum: the OCR.
};

struct RELOCO_POINTER mmc_command {
  std::uint8_t index = 0;
  std::uint32_t argument = 0;
  mmc_reply reply = mmc_reply::r1;
  reloco::span<std::byte> in{};        ///< Data from the card, or
  reloco::span<const std::byte> out{}; ///< to the card.
  std::uint16_t block_size = 512;      ///< Of the data; a multiple of 4.
  bool multiple = false;               ///< A command for any number of blocks.
  bool stop = false;                   ///< Ends the data with CMD12.
  std::uint32_t timeout_ms = 1'000;

  [[nodiscard]] std::size_t data_size() const noexcept { return in.size() + out.size(); }
};

struct mmc_response {
  /// The 32 bits of a short response in the first word; bits 127 to 0 of a long one, the highest first.
  reloco::array<std::uint32_t, 4> words{};
};

/** @brief What is wrong according to the card status in an R1. */
[[nodiscard]] inline reloco::result<void> mmc_check_status(std::uint32_t status) noexcept {
  using reloco::error;
  // Not bits 22 and 23, which are about the command before: a card that refuses one does not answer it.
  constexpr std::uint32_t errors = 0xFD39'8080;
  if ((status & errors) == 0)
    return {};
  if ((status & (1u << 26)) != 0)
    return reloco::unexpected(error::permission_denied); // write protection
  return reloco::unexpected((status & (1u << 31)) != 0 ? error::out_of_range : error::io_error);
}

struct mmc_bus {
  std::uint32_t hz = 400'000; ///< At most.
  std::uint8_t width = 1;     ///< Data lines.
  bool high_speed = false;    ///< The timing for more than 26 MHz.
};

} // namespace structo::hw
