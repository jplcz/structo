// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file spi_cadence.hpp
 * @brief `structo::hw::spi_cadence<Env>`: Cadence's SPI controller as in Xilinx' Zynq, ZynqMP and Versal
 * (`cdns,spi-r1p6`), for 32- and 64-bit Arm.
 *
 * @code
 * structo::hw::spi_cadence<my_env> controller(regs, env, {200'000'000}); // its clock; env: now_ms() and relax()
 * structo::hw::spi_device device(controller, {0, 0, 10'000'000});
 * @endcode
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

struct spi_cadence_options {
  std::uint32_t input_hz = 200'000'000; ///< The controller's clock.
  std::uint32_t timeout_ms = 100;       ///< Without any progress.
};

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER spi_cadence {
public:
  spi_cadence(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
              const spi_cadence_options &opts = {}) noexcept
      : regs_(regs, env), opts_(opts) {}

  /** @brief Chip selects 0 to 2. */
  [[nodiscard]] reloco::result<void> transfer(const spi_config &config, const spi_transfer &t) noexcept {
    if (config.mode > 3 || config.chip_select > 2)
      return reloco::unexpected(reloco::error::invalid_argument);
    std::uint32_t divider = 1; // of 2^(n + 1); 0 is not allowed
    while (divider < 7 && (opts_.input_hz >> (divider + 1)) > config.hz)
      ++divider;
    // Master, chip select by hand, none of them for now.
    const std::uint32_t cr =
        1u | (config.mode >> 1 & 1u) << 1 | (config.mode & 1u) << 2 | divider << 3 | no_chip | 1u << 14 | 1u << 17;
    RELOCO_RETURN_IF_ERROR(regs_.put(enable, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(interrupts_off, 0x7F));
    RELOCO_RETURN_IF_ERROR(drain());
    RELOCO_RETURN_IF_ERROR(regs_.put(status, 0x7F));
    RELOCO_RETURN_IF_ERROR(regs_.put(receive_threshold, 1));
    RELOCO_RETURN_IF_ERROR(regs_.put(control, cr));
    RELOCO_RETURN_IF_ERROR(regs_.put(enable, 1));
    RELOCO_RETURN_IF_ERROR(regs_.put(control, (cr & ~no_chip) | ((0xFu & ~(1u << config.chip_select)) << 10)));
    fifo queue{regs_};
    const auto r = detail::pump_spi(queue, regs_.env(), t, 128, opts_.timeout_ms);
    const auto ended = regs_.put(control, cr);
    const auto off = regs_.put(enable, 0);
    if (!r)
      return r;
    return ended ? off : ended;
  }

private:
  using window = detail::register_window<std::uint32_t, Env, Space>;

  static constexpr std::uint64_t control = 0x00, status = 0x04, interrupts_off = 0x0C, enable = 0x14, transmit = 0x1C,
                                 receive = 0x20, receive_threshold = 0x2C;
  static constexpr std::uint32_t no_chip = 0xFu << 10, not_empty = 1u << 4;

  struct RELOCO_POINTER fifo {
    const window &regs;

    [[nodiscard]] reloco::result<void> push(std::uint8_t v) const noexcept { return regs.put(transmit, v); }
    [[nodiscard]] reloco::result<reloco::optional<std::uint8_t>> pop() const noexcept {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t s, regs.get(status));
      if ((s & not_empty) == 0)
        return reloco::optional<std::uint8_t>();
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs.get(receive));
      return reloco::optional<std::uint8_t>(static_cast<std::uint8_t>(v & 0xFF));
    }
  };
  /** Throws away what a transfer that failed has left. */
  [[nodiscard]] reloco::result<void> drain() noexcept {
    const fifo queue{regs_};
    for (int i = 0; i < 128; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const auto v, queue.pop());
      if (!v)
        break;
    }
    return {};
  }

  window regs_;
  spi_cadence_options opts_;
};

} // namespace structo::hw
