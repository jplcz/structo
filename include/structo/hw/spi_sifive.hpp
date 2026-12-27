// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file spi_sifive.hpp
 * @brief `structo::hw::spi_sifive<Env>`: the SPI and QSPI controllers of SiFive's SoCs (`sifive,spi0`), for RV32 and
 * RV64.
 *
 * @code
 * structo::hw::spi_sifive<my_env> controller(regs, env, {500'000'000}); // its clock; env: now_ms() and relax()
 * structo::hw::spi_device device(controller, {0, 0, 50'000'000});
 * @endcode
 *
 * A controller that maps a flash into memory stops doing so: do not run from that flash.
 */

#include "detail/register_window.hpp"
#include "spi_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <structo/io_space_ref.hpp>

#include <cstdint>

namespace structo::hw {

struct spi_sifive_options {
  std::uint32_t input_hz = 500'000'000; ///< The controller's clock.
  std::uint32_t timeout_ms = 100;       ///< Without any progress.
};

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER spi_sifive {
public:
  spi_sifive(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
             const spi_sifive_options &opts = {}) noexcept
      : regs_(regs, env), opts_(opts) {}

  [[nodiscard]] reloco::result<void> transfer(const spi_config &config, const spi_transfer &t) noexcept {
    if (config.mode > 3 || config.hz == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    // The clock is input / (2 * (divider + 1)).
    const std::uint64_t twice = std::uint64_t{config.hz} * 2;
    std::uint32_t divider = twice >= opts_.input_hz ? 0 : (opts_.input_hz - 1) / static_cast<std::uint32_t>(twice);
    divider = divider > 0xFFF ? 0xFFF : divider;
    RELOCO_RETURN_IF_ERROR(regs_.put(flash_control, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(interrupts, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(clock_divider, divider));
    RELOCO_RETURN_IF_ERROR(regs_.put(clock_mode, static_cast<std::uint32_t>(config.mode)));
    RELOCO_RETURN_IF_ERROR(regs_.put(format, 8u << 16)); // 8 bits, one line, highest bit first
    RELOCO_RETURN_IF_ERROR(regs_.put(chip_id, config.chip_select));
    fifo queue{regs_};
    for (int i = 0; i < 8; ++i) { // what a transfer that failed has left
      RELOCO_ASSIGN_OR_RETURN(const auto v, queue.pop());
      if (!v)
        break;
    }
    RELOCO_RETURN_IF_ERROR(regs_.put(chip_mode, hold));
    const auto r = detail::pump_spi(queue, regs_.env(), t, 8, opts_.timeout_ms);
    const auto ended = regs_.put(chip_mode, automatic); // lets go of the device
    return r ? ended : r;
  }

private:
  using window = detail::register_window<std::uint32_t, Env, Space>;

  static constexpr std::uint64_t clock_divider = 0x00, clock_mode = 0x04, chip_id = 0x10, chip_mode = 0x18,
                                 format = 0x40, transmit = 0x48, receive = 0x4C, flash_control = 0x60,
                                 interrupts = 0x70;
  static constexpr std::uint32_t automatic = 0, hold = 2, empty = 1u << 31;

  struct RELOCO_POINTER fifo {
    const window &regs;

    [[nodiscard]] reloco::result<void> push(std::uint8_t v) const noexcept { return regs.put(transmit, v); }
    [[nodiscard]] reloco::result<reloco::optional<std::uint8_t>> pop() const noexcept {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs.get(receive));
      return (v & empty) != 0 ? reloco::optional<std::uint8_t>()
                              : reloco::optional<std::uint8_t>(static_cast<std::uint8_t>(v & 0xFF));
    }
  };

  window regs_;
  spi_sifive_options opts_;
};

} // namespace structo::hw
