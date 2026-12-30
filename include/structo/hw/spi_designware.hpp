// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file spi_designware.hpp
 * @brief `structo::hw::spi_designware<Env>`: Synopsys' DesignWare SSI, which is in SoCs of every architecture:
 * Rockchip, Intel's SoC FPGAs and Atoms, StarFive, Canaan, T-Head, the Raspberry Pi 5 and RP2040.
 *
 * @code
 * structo::hw::spi_designware_options opts;
 * opts.input_hz = 200'000'000;
 * structo::hw::spi_designware<my_env> controller(regs, env, opts);
 * structo::hw::spi_device device(controller, {0, 0, 20'000'000});
 * @endcode
 *
 * `Env` has `now_ms()` and `relax()`, and should have
 * @code
 *   void chip_select(unsigned chip_select, bool on) const noexcept; // on: pulls the line low
 * @endcode
 * for a chip select on a GPIO. The controller's own ends the transfer whenever its FIFO runs empty: without this
 * function, mask interrupts during a transfer, and even so a bus that is fast for the CPU will not work.
 */

#include "detail/register_window.hpp"
#include "spi_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <structo/io_space_ref.hpp>

#include <cstdint>
#include <type_traits>
#include <utility>

namespace structo::hw {

struct spi_designware_options {
  std::uint32_t input_hz = 100'000'000; ///< The controller's clock.
  std::uint32_t timeout_ms = 100;       ///< Without any progress.
  /// The newer DWC_ssi (`snps,dwc-ssi-1.01a`), whose control register is laid out differently.
  bool dwc_ssi = false;
};

namespace detail {
template <typename Env, typename = void> struct has_chip_select : std::false_type {};
template <typename Env>
struct has_chip_select<Env, std::void_t<decltype(std::declval<const Env &>().chip_select(0u, true))>> : std::true_type {
};
} // namespace detail

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER spi_designware {
public:
  spi_designware(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
                 const spi_designware_options &opts = {}) noexcept
      : regs_(regs, env), opts_(opts) {}

  [[nodiscard]] reloco::result<void> transfer(const spi_config &config, const spi_transfer &t) noexcept {
    if (config.mode > 3 || config.hz == 0 || config.chip_select > 15)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (t.size() == 0)
      return {};
    if (t.waits && !detail::has_chip_select<Env>::value)
      return reloco::unexpected(reloco::error::unsupported_operation);
    RELOCO_RETURN_IF_ERROR(regs_.put(enable, 0));
    if (depth_ == 0)
      RELOCO_RETURN_IF_ERROR(measure());
    // The divider is even, and 2 at least.
    std::uint32_t divider = opts_.input_hz / config.hz + (opts_.input_hz % config.hz != 0 ? 1 : 0);
    divider = divider < 2 ? 2 : divider > 0xFFFE ? 0xFFFE : (divider + 1) & ~1u;
    const std::uint32_t mode = config.mode;
    const std::uint32_t cr = opts_.dwc_ssi ? 7u | mode << 8 | 1u << 31 : (wide_ ? 7u << 16 : 7u) | mode << 6;
    RELOCO_RETURN_IF_ERROR(regs_.put(control, cr));
    RELOCO_RETURN_IF_ERROR(regs_.put(baud, divider));
    RELOCO_RETURN_IF_ERROR(regs_.put(interrupt_mask, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(chips, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(enable, 1));
    select(config.chip_select, true);
    const auto r = run(config, t);
    select(config.chip_select, false);
    const auto off = regs_.put(enable, 0); // also empties the FIFOs
    return r ? off : r;
  }

private:
  using window = detail::register_window<std::uint32_t, Env, Space>;

  static constexpr std::uint64_t control = 0x00, enable = 0x08, chips = 0x10, baud = 0x14, transmit_threshold = 0x18,
                                 status = 0x28, interrupt_mask = 0x2C, data = 0x60;
  static constexpr std::uint32_t busy = 1u << 0, transmit_empty = 1u << 2, not_empty = 1u << 3;

  struct RELOCO_POINTER fifo {
    const window &regs;

    [[nodiscard]] reloco::result<void> push(std::uint8_t v) const noexcept { return regs.put(data, v); }
    [[nodiscard]] reloco::result<reloco::optional<std::uint8_t>> pop() const noexcept {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t s, regs.get(status));
      if ((s & not_empty) == 0)
        return reloco::optional<std::uint8_t>();
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs.get(data));
      return reloco::optional<std::uint8_t>(static_cast<std::uint8_t>(v & 0xFF));
    }
  };

  void select(unsigned chip_select, bool on) const noexcept {
    if constexpr (detail::has_chip_select<Env>::value)
      regs_.env().chip_select(chip_select, on);
    else
      (void)chip_select, (void)on;
  }

  [[nodiscard]] reloco::result<void> run(const spi_config &config, const spi_transfer &t) noexcept {
    // Nothing goes out before a chip is selected, so the first bytes can be queued: as many as fit.
    const std::size_t first = t.waits ? t.command.size() : t.size();
    starter queue{{regs_}, 1u << config.chip_select, first < depth_ ? first : depth_};
    RELOCO_RETURN_IF_ERROR(detail::pump_spi(queue, regs_.env(), t, depth_, opts_.timeout_ms));
    RELOCO_RETURN_IF_ERROR(regs_.wait(
        status, [](std::uint32_t s) noexcept { return (s & (busy | transmit_empty)) == transmit_empty; },
        opts_.timeout_ms));
    return {};
  }
  struct RELOCO_POINTER starter {
    fifo queue;
    std::uint32_t chip;
    std::size_t before_start;

    [[nodiscard]] reloco::result<void> push(std::uint8_t v) noexcept {
      RELOCO_RETURN_IF_ERROR(queue.push(v));
      if (before_start != 0 && --before_start == 0)
        return queue.regs.put(chips, chip);
      return {};
    }
    [[nodiscard]] reloco::result<reloco::optional<std::uint8_t>> pop() noexcept { return queue.pop(); }
  };

  /** Finds out how deep the FIFOs are, and where the control register has the size of a word. */
  [[nodiscard]] reloco::result<void> measure() noexcept {
    std::uint32_t depth = 1;
    for (; depth < 256; ++depth) { // the threshold takes values below the depth only
      RELOCO_RETURN_IF_ERROR(regs_.put(transmit_threshold, depth));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.get(transmit_threshold));
      if (v != depth)
        break;
    }
    RELOCO_RETURN_IF_ERROR(regs_.put(transmit_threshold, 0));
    if (depth < 2)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_RETURN_IF_ERROR(regs_.put(control, 0xFFFF'FFFF));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t cr, regs_.get(control));
    wide_ = (cr & 0xF) == 0;
    depth_ = depth;
    return {};
  }

  window regs_;
  spi_designware_options opts_;
  std::size_t depth_ = 0;
  bool wide_ = false;
};

} // namespace structo::hw
