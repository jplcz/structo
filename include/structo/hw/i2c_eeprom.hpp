// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file i2c_eeprom.hpp
 * @brief `structo::hw::i2c_eeprom<Env>`: serial EEPROMs of the 24C family, and what looks like one: the SPD of memory
 * modules, FRAMs, the ID chips of expansion boards.
 *
 * @code
 * structo::hw::i2c_eeprom_options opts; // of the chip: its size, its pages, how many bytes an address has
 * opts.size = 32768;
 * opts.page = 64;
 * opts.address_bytes = 2;
 * structo::hw::i2c_eeprom<my_env> eeprom(i2c, 0x50, env, opts); // env: now_ms() and relax()
 * RELOCO_RETURN_IF_ERROR(eeprom.write(100, data));
 * RELOCO_RETURN_IF_ERROR(eeprom.read(100, buffer));
 * @endcode
 *
 * A loss of power during a write leaves the page it was at undefined.
 */

#include "i2c_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct i2c_eeprom_options {
  std::size_t size = 256;
  std::size_t page = 8;             ///< What the chip writes at once.
  std::uint8_t address_bytes = 1;   ///< 1 up to 2 KiB (above 256 bytes, the chip takes several I2C addresses), else 2.
  std::uint32_t write_time_ms = 20; ///< The longest the chip is busy with a page.
};

template <typename Env> class RELOCO_POINTER i2c_eeprom {
public:
  i2c_eeprom(i2c_ref bus RELOCO_LIFETIMEBOUND, std::uint8_t address, const Env &env RELOCO_LIFETIMEBOUND,
             const i2c_eeprom_options &opts = {}) noexcept
      : bus_(bus), env_(env), opts_(opts), address_(address) {}

  [[nodiscard]] std::size_t size() const noexcept { return opts_.size; }

  [[nodiscard]] reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) const noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, out.size()));
    while (!out.empty()) {
      // Up to where the next I2C address begins.
      const std::size_t n = std::min({out.size(), block() - at % block(), bus_.max_reply()});
      const place where = place_of(at);
      RELOCO_RETURN_IF_ERROR(
          bus_.write_read(where.device, where.bytes.as_span().first(opts_.address_bytes), out.first(n)));
      at += n;
      out = out.subspan(n);
    }
    return {};
  }

  /** @brief `timed_out` if the chip does not come back after a page. */
  [[nodiscard]] reloco::result<void> write(std::size_t at, reloco::span<const std::byte> data) const noexcept {
    RELOCO_RETURN_IF_ERROR(check(at, data.size()));
    while (!data.empty()) {
      const std::size_t n = std::min({data.size(), opts_.page - at % opts_.page, bus_.max_write()});
      const place where = place_of(at);
      RELOCO_RETURN_IF_ERROR(bus_.write(where.device, where.bytes.as_span().first(opts_.address_bytes), data.first(n)));
      RELOCO_RETURN_IF_ERROR(ready(where.device));
      at += n;
      data = data.subspan(n);
    }
    return {};
  }

private:
  using error = reloco::error;

  struct place {
    std::uint8_t device;
    reloco::array<std::byte, 2> bytes;
  };

  [[nodiscard]] std::size_t block() const noexcept { return opts_.address_bytes == 1 ? 0x100 : 0x1'0000; }
  [[nodiscard]] place place_of(std::size_t at) const noexcept {
    place out{static_cast<std::uint8_t>(address_ + at / block()), {}};
    if (opts_.address_bytes == 1)
      out.bytes[0] = static_cast<std::byte>(at & 0xFF);
    else
      out.bytes = {static_cast<std::byte>((at >> 8) & 0xFF), static_cast<std::byte>(at & 0xFF)};
    return out;
  }
  [[nodiscard]] reloco::result<void> check(std::size_t at, std::size_t n) const noexcept {
    if (opts_.address_bytes < 1 || opts_.address_bytes > 2 || opts_.page == 0 || bus_.max_reply() == 0 ||
        bus_.max_write() == 0)
      return reloco::unexpected(error::invalid_argument);
    return at > opts_.size || n > opts_.size - at ? reloco::unexpected(error::out_of_bounds) : reloco::result<void>();
  }
  /** Waits until the chip answers again: while it writes, it does not. */
  [[nodiscard]] reloco::result<void> ready(std::uint8_t device) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > opts_.write_time_ms;
      RELOCO_ASSIGN_OR_RETURN(const bool there, bus_.probe(device));
      if (there)
        return {};
      if (late)
        return reloco::unexpected(error::timed_out);
      env_.relax();
    }
  }

  i2c_ref bus_;
  const Env &env_;
  i2c_eeprom_options opts_;
  std::uint8_t address_;
};

} // namespace structo::hw
