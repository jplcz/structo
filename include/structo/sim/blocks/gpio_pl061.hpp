// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gpio_pl061.hpp
 * @brief `structo::sim::gpio_pl061`: a model of the Arm PL061 8-pin GPIO controller (the "standard" Arm GPIO, used
 * e.g. by QEMU's virt board). See docs/sim_gpio.md for the rule set.
 *
 * @code
 * structo::sim::gpio_pl061 gpio;
 * structo::sim::bus<4, 2> bus;
 * (void)bus.try_map(0x0903'0000, gpio.registers("gpio0"));
 *
 * // Called when a pin driven as an output changes. levels: all 8 pin levels; changed: which output pins moved.
 * auto on_pins = [&board](std::uint8_t levels, std::uint8_t changed) noexcept { board.pins(levels, changed); };
 * gpio.set_output_sink(on_pins);
 * gpio.irq().connect(gic_spi_level);              // combined interrupt, level
 *
 * gpio.set_input(3, true);                         // the outside world drives pin 3 high
 * @endcode
 */

#include "../../arch/arm/gpio_pl061.hpp"
#include "../device.hpp"
#include "../irq.hpp"
#include "../reg_bank.hpp"
#include "../sim_types.hpp"

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::sim {

/** @brief Called when output-driven pins change level. */
using gpio_out_fn = reloco::function_ref<void(std::uint8_t levels, std::uint8_t changed)>;

namespace detail {

namespace gp = structo::arch::arm::pl061_regs;

inline constexpr std::size_t gpio_idx_dir = 0;
inline constexpr std::size_t gpio_idx_is = 1;
inline constexpr std::size_t gpio_idx_ibe = 2;
inline constexpr std::size_t gpio_idx_iev = 3;
inline constexpr std::size_t gpio_idx_ie = 4;
inline constexpr std::size_t gpio_idx_ris = 5;
inline constexpr std::size_t gpio_idx_mis = 6;
inline constexpr std::size_t gpio_idx_ic = 7;
inline constexpr std::size_t gpio_idx_afsel = 8;
inline constexpr std::size_t gpio_idx_id = 9;
inline constexpr std::size_t gpio_reg_count = gpio_idx_id + 8;

[[nodiscard]] constexpr reloco::array<reg_def, gpio_reg_count> make_gpio_defs() noexcept {
  reloco::array<reg_def, gpio_reg_count> d{};
  constexpr bool rd = true;
  constexpr bool wr = true;
  constexpr std::uint32_t all = 0xffff'ffffu;
  constexpr std::uint32_t rw8 = ~0xffu;
  d[gpio_idx_dir] = reg_def{gp::dir, 0, rw8, 0, 0, 0, false, wr};
  d[gpio_idx_is] = reg_def{gp::is, 0, rw8, 0, 0, 0, false, wr};
  d[gpio_idx_ibe] = reg_def{gp::ibe, 0, rw8, 0, 0, 0, false, wr};
  d[gpio_idx_iev] = reg_def{gp::iev, 0, rw8, 0, 0, 0, false, wr};
  d[gpio_idx_ie] = reg_def{gp::ie, 0, rw8, 0, 0, 0, false, wr};
  d[gpio_idx_ris] = reg_def{gp::ris, 0, all, 0, 0, 0, rd, false};
  d[gpio_idx_mis] = reg_def{gp::mis, 0, all, 0, 0, 0, rd, false};
  d[gpio_idx_ic] = reg_def{gp::ic, 0, 0, 0, 0, 0, false, wr};
  d[gpio_idx_afsel] = reg_def{gp::afsel, 0, rw8, 0, 0, 0, false, false};
  const reloco::array<std::uint32_t, 8> ids{{0x61, 0x10, 0x04, 0x00, 0x0d, 0xf0, 0x05, 0xb1}};
  for (std::size_t k = 0; k < 8; ++k)
    d[gpio_idx_id + k] =
        reg_def{static_cast<std::uint32_t>(gp::periph_id0 + 4 * k), ids[k], all, 0, 0, 0, false, false};
  return d;
}

inline constexpr reloco::array<reg_def, gpio_reg_count> gpio_defs = make_gpio_defs();

} // namespace detail

/** @brief PL061 model: 8 pins, one combined interrupt line. Neither copyable nor movable. Shared (Rust `&self`):
 * the bus mapping and the host side both use it through const references, its state is in cells. */
class RELOCO_OWNER gpio_pl061 {
public:
  gpio_pl061() noexcept : bank_(detail::gpio_defs) { reset(); }
  gpio_pl061(const gpio_pl061 &) = delete;
  gpio_pl061 &operator=(const gpio_pl061 &) = delete;
  gpio_pl061(gpio_pl061 &&) = delete;
  gpio_pl061 &operator=(gpio_pl061 &&) = delete;

  /** @brief The register page as a mappable device. */
  [[nodiscard]] device registers(const char *RELOCO_STATIC_STR name = "gpio",
                                 std::uint64_t window_size = 0x1000) const & noexcept RELOCO_LIFETIMEBOUND {
    return device(*this, window_size, name);
  }

  /** @brief The device interface: `GPIODATA` (address bits [9:2] select the pins) or a register. */
  [[nodiscard]] bus_status access(std::uint64_t offset, txn &t) const noexcept {
    if (offset >= detail::gp::data_window)
      return bank_.access(offset, t, *this);
    if ((offset & 3u) != 0 || t.size > 4 || !valid_access_size(t.size))
      return bus_status::bad_access;
    const auto mask = static_cast<std::uint32_t>((offset >> 2) & 0xffu);
    if (t.write) {
      const auto v = static_cast<std::uint32_t>(t.data & 0xffu);
      out_.set(((out_.get() & ~mask) | (v & mask)) & 0xffu);
      refresh();
    } else {
      t.data = pins32() & mask;
    }
    return bus_status::ok;
  }

  [[nodiscard]] irq_out &irq() & noexcept RELOCO_LIFETIMEBOUND { return irq_; }
  [[nodiscard]] irq_out &irq() && = delete;

  /** @brief Installs the callback for output pin changes (replacing any previous). */
  void set_output_sink(gpio_out_fn fn RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept { out_fn_ = fn; }
  /** @brief Removes the output sink. */
  void clear_output_sink() noexcept { out_fn_.reset(); }

  /** @brief Drives external input level of @p pin (0..7). Returns false for a bad pin. Only visible on pins
   * configured as inputs. */
  bool set_input(unsigned pin, bool level) const noexcept {
    if (pin >= 8)
      return false;
    const std::uint32_t bit = 1u << pin;
    const std::uint32_t in = in_.get();
    in_.set(level ? (in | bit) : (in & ~bit & 0xffu));
    refresh();
    return true;
  }

  /** @brief Drives all external inputs at once. */
  void set_inputs(std::uint8_t levels) const noexcept {
    in_.set(levels);
    refresh();
  }

  /** @brief Current level of every pin: output latch for outputs, external level for inputs. */
  [[nodiscard]] std::uint8_t pins() const noexcept { return static_cast<std::uint8_t>(pins32() & 0xffu); }

  /** @brief `GPIOAFSEL`: pins handed to an alternate function. */
  [[nodiscard]] std::uint8_t alt_function() const noexcept {
    return static_cast<std::uint8_t>(bank_.value(detail::gpio_idx_afsel) & 0xffu);
  }

  /** @brief Back to power-on state; external input levels are kept. */
  void reset() const noexcept {
    bank_.reset();
    out_.set(0);
    sticky_.set(0);
    prev_.set(pins32());
    irq_.set(false);
  }

  [[nodiscard]] const reg_bank<detail::gpio_reg_count> &bank() const & noexcept RELOCO_LIFETIMEBOUND { return bank_; }
  const reg_bank<detail::gpio_reg_count> &bank() const && = delete;

private:
  template <std::size_t> friend class reg_bank; // the bank calls on_read/on_write

  // Internals use 32-bit values masked to 8 bits, so no narrowing casts are needed in the arithmetic.
  [[nodiscard]] std::uint32_t reg8(std::size_t idx) const noexcept { return bank_.value(idx) & 0xffu; }

  [[nodiscard]] std::uint32_t pins32() const noexcept {
    const std::uint32_t dir = reg8(detail::gpio_idx_dir);
    return ((dir & out_.get()) | (~dir & in_.get())) & 0xffu;
  }

  [[nodiscard]] std::uint32_t raw_status() const noexcept {
    const std::uint32_t is = reg8(detail::gpio_idx_is);
    const std::uint32_t iev = reg8(detail::gpio_idx_iev);
    const std::uint32_t prev = prev_.get();
    const std::uint32_t lvl = is & ((iev & prev) | (~iev & ~prev));
    return ((sticky_.get() & ~is) | lvl) & 0xffu;
  }

  /** Detects edges and level changes since the last call, latches edge interrupts, notifies sinks, updates irq. */
  void refresh() const noexcept {
    const std::uint32_t now = pins32();
    const std::uint32_t changed = (now ^ prev_.get()) & 0xffu;
    const std::uint32_t is = reg8(detail::gpio_idx_is);
    const std::uint32_t ibe = reg8(detail::gpio_idx_ibe);
    const std::uint32_t iev = reg8(detail::gpio_idx_iev);
    const std::uint32_t rising = changed & now;
    const std::uint32_t falling = changed & ~now;
    const std::uint32_t hit = (ibe & changed) | (~ibe & ((iev & rising) | (~iev & falling)));
    sticky_.set((sticky_.get() | (hit & ~is)) & 0xffu);
    prev_.set(now);
    const std::uint32_t out_changed = changed & reg8(detail::gpio_idx_dir);
    if (out_changed != 0 && out_fn_)
      (*out_fn_)(static_cast<std::uint8_t>(now & 0xffu), static_cast<std::uint8_t>(out_changed & 0xffu));
    irq_.set((raw_status() & reg8(detail::gpio_idx_ie)) != 0);
  }

  std::uint32_t on_read(std::size_t index, std::uint32_t value) const noexcept {
    if (index == detail::gpio_idx_ris)
      return raw_status();
    if (index == detail::gpio_idx_mis)
      return raw_status() & reg8(detail::gpio_idx_ie);
    return value;
  }

  std::uint32_t on_write(std::size_t index, std::uint32_t /*old_value*/, std::uint32_t new_value,
                         std::uint32_t raw) const noexcept {
    if (index == detail::gpio_idx_ic) {
      sticky_.set(sticky_.get() & ~raw & 0xffu);
      refresh();
      return 0;
    }
    bank_.set_value(index, new_value);
    refresh();
    return new_value;
  }

  reloco::optional<gpio_out_fn> out_fn_{};

  reg_bank<detail::gpio_reg_count> bank_;
  irq_out irq_;
  reloco::cell<std::uint32_t> in_{0};
  reloco::cell<std::uint32_t> out_{0};
  reloco::cell<std::uint32_t> prev_{0};
  reloco::cell<std::uint32_t> sticky_{0};
};

} // namespace structo::sim
