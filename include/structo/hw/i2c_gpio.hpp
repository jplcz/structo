// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file i2c_gpio.hpp
 * @brief `structo::hw::i2c_gpio<Pins>`: an I2C bus on two pins.
 *
 * @code
 * struct my_pins { // open drain, with pull-ups: a line that nobody pulls low is high
 *   void scl(bool high) noexcept; // false pulls the line low, true lets go of it
 *   void sda(bool high) noexcept;
 *   bool scl() noexcept;          // what is on the line
 *   bool sda() noexcept;
 *   void delay() noexcept;        // half a bit: 5 us for 100 kHz
 * };
 *
 * structo::hw::i2c_gpio<my_pins> bus(pins);
 * @endcode
 *
 * Devices may stretch the clock. One that holds SDA low because a reset hit it in the middle of a byte is freed before
 * the next transfer. There must be no other master on the bus.
 */

#include "i2c_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

template <typename Pins> class RELOCO_POINTER i2c_gpio {
public:
  /** @param stretch For how many `delay()`s a device may hold the clock. */
  explicit i2c_gpio(Pins &pins RELOCO_LIFETIMEBOUND, std::uint32_t stretch = 10'000) noexcept
      : pins_(pins), stretch_(stretch) {}

  [[nodiscard]] reloco::result<void> transfer(const i2c_transfer &t) noexcept {
    RELOCO_RETURN_IF_ERROR(free_bus());
    const auto r = run(t);
    const auto stopped = stop();
    return r ? stopped : r;
  }

private:
  using error = reloco::error;

  [[nodiscard]] reloco::result<void> run(const i2c_transfer &t) noexcept {
    if (t.written() != 0 || t.reply.empty()) {
      RELOCO_RETURN_IF_ERROR(start(static_cast<std::uint8_t>(t.address << 1)));
      for (std::size_t i = 0; i < t.written(); ++i) {
        RELOCO_ASSIGN_OR_RETURN(const bool taken, write(t.out(i)));
        if (!taken)
          return reloco::unexpected(error::io_error);
      }
    }
    if (t.reply.empty())
      return {};
    RELOCO_RETURN_IF_ERROR(start(static_cast<std::uint8_t>((t.address << 1) | 1)));
    for (std::size_t i = 0; i < t.reply.size(); ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t v, read(i + 1 == t.reply.size()));
      t.reply[i] = std::byte{v};
    }
    return {};
  }

  /** Lets go of the clock, and waits until everybody has. */
  [[nodiscard]] reloco::result<void> clock_high() noexcept {
    pins_.scl(true);
    for (std::uint32_t i = 0; !pins_.scl(); ++i) {
      if (i == stretch_)
        return reloco::unexpected(error::timed_out);
      pins_.delay();
    }
    pins_.delay();
    return {};
  }
  void clock_low() noexcept {
    pins_.scl(false);
    pins_.delay();
  }

  [[nodiscard]] reloco::result<void> free_bus() noexcept {
    pins_.sda(true);
    for (int i = 0; i < 9; ++i) {
      RELOCO_RETURN_IF_ERROR(clock_high());
      if (pins_.sda())
        return {};
      clock_low(); // a device is sending: let it finish its byte
    }
    RELOCO_RETURN_IF_ERROR(clock_high());
    return pins_.sda() ? reloco::result<void>() : reloco::unexpected(error::io_error);
  }

  /** A start, or a repeated one, and the address. */
  [[nodiscard]] reloco::result<void> start(std::uint8_t address) noexcept {
    pins_.sda(true);
    pins_.delay();
    RELOCO_RETURN_IF_ERROR(clock_high());
    pins_.sda(false);
    pins_.delay();
    clock_low();
    RELOCO_ASSIGN_OR_RETURN(const bool there, write(address));
    return there ? reloco::result<void>() : reloco::unexpected(error::not_found);
  }
  [[nodiscard]] reloco::result<void> stop() noexcept {
    pins_.scl(false);
    pins_.sda(false);
    pins_.delay();
    RELOCO_RETURN_IF_ERROR(clock_high());
    pins_.sda(true);
    pins_.delay();
    return {};
  }

  /** Writes a byte; whether the device acknowledged it. */
  [[nodiscard]] reloco::result<bool> write(std::uint8_t v) noexcept {
    for (unsigned mask = 0x80; mask != 0; mask >>= 1) {
      pins_.sda((v & mask) != 0);
      pins_.delay();
      RELOCO_RETURN_IF_ERROR(clock_high());
      clock_low();
    }
    pins_.sda(true);
    pins_.delay();
    RELOCO_RETURN_IF_ERROR(clock_high());
    const bool acknowledged = !pins_.sda();
    clock_low();
    return acknowledged;
  }
  [[nodiscard]] reloco::result<std::uint8_t> read(bool last) noexcept {
    pins_.sda(true);
    unsigned v = 0;
    for (int i = 0; i < 8; ++i) {
      pins_.delay();
      RELOCO_RETURN_IF_ERROR(clock_high());
      v = (v << 1) | (pins_.sda() ? 1u : 0u);
      clock_low();
    }
    pins_.sda(last);
    pins_.delay();
    RELOCO_RETURN_IF_ERROR(clock_high());
    clock_low();
    pins_.sda(true);
    return static_cast<std::uint8_t>(v);
  }

  Pins &pins_;
  std::uint32_t stretch_;
};

} // namespace structo::hw
