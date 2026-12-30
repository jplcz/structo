// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file spi_gpio.hpp
 * @brief `structo::hw::spi_gpio<Pins>`: an SPI bus on GPIO pins.
 *
 * @code
 * struct my_pins {
 *   void select(unsigned chip_select, bool on) noexcept; // on: pulls the line low
 *   void sck(bool high) noexcept;
 *   void mosi(bool high) noexcept;
 *   bool miso() noexcept;
 *   void delay() noexcept; // half a clock; nothing at all is fine for most devices
 * };
 *
 * structo::hw::spi_gpio<my_pins> controller(pins);
 * structo::hw::spi_device device(controller, {0, 3});
 * @endcode
 *
 * The clock is what `delay()` makes of it: `spi_config::hz` is ignored.
 */

#include "spi_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

template <typename Pins> class RELOCO_POINTER spi_gpio {
public:
  explicit spi_gpio(Pins &pins RELOCO_LIFETIMEBOUND) noexcept : pins_(pins) {}

  [[nodiscard]] reloco::result<void> transfer(const spi_config &config, const spi_transfer &t) noexcept {
    if (config.mode > 3)
      return reloco::unexpected(reloco::error::invalid_argument);
    const bool idle = (config.mode & 2) != 0, late = (config.mode & 1) != 0;
    pins_.sck(idle);
    pins_.delay();
    pins_.select(config.chip_select, true);
    pins_.delay();
    bool ready = true;
    for (std::size_t i = 0; ready && i < t.size(); ++i) {
      const std::uint8_t in = exchange(t.sent(i), idle, late);
      t.received(i, in);
      if (t.waits && i + 1 == t.command.size())
        ready = wait(in, idle, late);
    }
    pins_.delay();
    pins_.select(config.chip_select, false);
    pins_.delay();
    if (!ready)
      return reloco::unexpected(reloco::error::timed_out);
    return {};
  }

private:
  /** Reads until bit 0 is set, up to 64 KiB. */
  [[nodiscard]] bool wait(std::uint8_t last, bool idle, bool late) noexcept {
    for (int i = 0; (last & 1) == 0 && i < 65'536; ++i)
      last = exchange(0, idle, late);
    return (last & 1) != 0;
  }
  /** With @p late, data changes at the first edge of the clock and is read at the second, else one edge earlier. */
  [[nodiscard]] std::uint8_t exchange(std::uint8_t v, bool idle, bool late) noexcept {
    unsigned in = 0;
    for (unsigned mask = 0x80; mask != 0; mask >>= 1) {
      if (late)
        pins_.sck(!idle);
      pins_.mosi((v & mask) != 0);
      pins_.delay();
      pins_.sck(late ? idle : !idle);
      in = (in << 1) | (pins_.miso() ? 1u : 0u);
      pins_.delay();
      if (!late)
        pins_.sck(idle);
    }
    return static_cast<std::uint8_t>(in);
  }

  Pins &pins_;
};

} // namespace structo::hw
