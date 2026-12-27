// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file i2c_imx.hpp
 * @brief `structo::hw::i2c_imx<Env>`: the I2C controller of NXP's i.MX SoCs, for 32- and 64-bit Arm.
 *
 * @code
 * structo::hw::i2c_imx_options opts;
 * opts.divider = structo::hw::i2c_imx_divider(66'000'000, 100'000); // the controller's clock, and the bus's
 * structo::hw::i2c_imx<my_env> bus(regs, env, opts);                // env: now_ms() and relax()
 * @endcode
 */

#include "detail/register_window.hpp"
#include "i2c_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct i2c_imx_options {
  std::uint8_t divider = 0x3F;   ///< From `i2c_imx_divider()`. This one is for 100 kHz at up to 204 MHz.
  std::uint32_t timeout_ms = 50; ///< For each byte.
};

/** @brief The value of the divider register for at most @p bus_hz; the slowest there is if none is slow enough. */
[[nodiscard]] constexpr std::uint8_t i2c_imx_divider(std::uint32_t input_hz, std::uint32_t bus_hz) noexcept {
  struct entry {
    std::uint16_t divide;
    std::uint8_t code;
  };
  constexpr reloco::array<entry, 50> table{
      entry{22, 0x20},   entry{24, 0x21},   entry{26, 0x22},   entry{28, 0x23},   entry{30, 0x00},   entry{32, 0x24},
      entry{36, 0x25},   entry{40, 0x26},   entry{42, 0x03},   entry{44, 0x27},   entry{48, 0x28},   entry{52, 0x05},
      entry{56, 0x29},   entry{60, 0x06},   entry{64, 0x2A},   entry{72, 0x2B},   entry{80, 0x2C},   entry{88, 0x09},
      entry{96, 0x2D},   entry{104, 0x0A},  entry{112, 0x2E},  entry{128, 0x2F},  entry{144, 0x0C},  entry{160, 0x30},
      entry{192, 0x31},  entry{224, 0x32},  entry{240, 0x0F},  entry{256, 0x33},  entry{288, 0x10},  entry{320, 0x34},
      entry{384, 0x35},  entry{448, 0x36},  entry{480, 0x13},  entry{512, 0x37},  entry{576, 0x14},  entry{640, 0x38},
      entry{768, 0x39},  entry{896, 0x3A},  entry{960, 0x17},  entry{1024, 0x3B}, entry{1152, 0x18}, entry{1280, 0x3C},
      entry{1536, 0x3D}, entry{1792, 0x3E}, entry{1920, 0x1B}, entry{2048, 0x3F}, entry{2304, 0x1C}, entry{2560, 0x1D},
      entry{3072, 0x1E}, entry{3840, 0x1F}};
  for (const entry &e : table)
    if (input_hz / e.divide < bus_hz || (input_hz / e.divide == bus_hz && input_hz % e.divide == 0))
      return e.code;
  return 0x1F;
}

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER i2c_imx {
public:
  i2c_imx(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
          const i2c_imx_options &opts = {}) noexcept
      : regs_(regs, env), opts_(opts) {}

  [[nodiscard]] reloco::result<void> transfer(const i2c_transfer &t) noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.put(divider, opts_.divider));
    RELOCO_RETURN_IF_ERROR(regs_.put(status, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(control, enable));
    RELOCO_RETURN_IF_ERROR(
        regs_.wait(status, [](std::uint32_t s) noexcept { return (s & bus_busy) == 0; }, opts_.timeout_ms));
    const auto r = run(t);
    // The end of a reply has stopped the bus already; doing it again does no harm.
    const auto stopped = regs_.put(control, enable);
    const auto idle =
        regs_.wait(status, [](std::uint32_t s) noexcept { return (s & bus_busy) == 0; }, opts_.timeout_ms);
    (void)regs_.put(control, 0);
    if (!r)
      return r;
    if (!stopped)
      return stopped;
    return idle ? reloco::result<void>() : reloco::unexpected(idle.error());
  }

private:
  using error = reloco::error;

  static constexpr std::uint64_t divider = 0x04, control = 0x08, status = 0x0C, data = 0x10;
  static constexpr std::uint32_t enable = 1u << 7, master = 1u << 5, sending = 1u << 4, no_acknowledge = 1u << 3,
                                 repeat_start = 1u << 2;
  static constexpr std::uint32_t bus_busy = 1u << 5, lost = 1u << 4, done = 1u << 1, refused = 1u << 0;

  [[nodiscard]] reloco::result<void> run(const i2c_transfer &t) noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.put(control, enable | master | sending));
    const auto started =
        regs_.wait(status, [](std::uint32_t s) noexcept { return (s & (bus_busy | lost)) != 0; }, opts_.timeout_ms);
    if (!started)
      return reloco::unexpected(started.error());
    if ((*started & lost) != 0)
      return reloco::unexpected(error::busy);
    if (t.written() != 0 || t.reply.empty()) {
      RELOCO_RETURN_IF_ERROR(send(static_cast<std::uint32_t>(t.address) << 1, error::not_found));
      for (std::size_t i = 0; i < t.written(); ++i)
        RELOCO_RETURN_IF_ERROR(send(t.out(i), error::io_error));
      if (t.reply.empty())
        return {};
      RELOCO_RETURN_IF_ERROR(regs_.put(control, enable | master | sending | repeat_start));
    }
    RELOCO_RETURN_IF_ERROR(send((static_cast<std::uint32_t>(t.address) << 1) | 1, error::not_found));
    return receive(t.reply);
  }

  /** Waits for the end of a byte. */
  [[nodiscard]] reloco::result<std::uint32_t> byte_done() noexcept {
    const auto s =
        regs_.wait(status, [](std::uint32_t v) noexcept { return (v & (done | lost)) != 0; }, opts_.timeout_ms);
    if (!s)
      return reloco::unexpected(s.error());
    RELOCO_RETURN_IF_ERROR(regs_.put(status, 0));
    if ((*s & lost) != 0)
      return reloco::unexpected(error::busy);
    return std::uint32_t{*s};
  }
  [[nodiscard]] reloco::result<void> send(std::uint32_t v, error if_refused) noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.put(data, v));
    const auto s = byte_done();
    if (s)
      return (*s & refused) == 0 ? reloco::result<void>() : reloco::unexpected(if_refused);
    if (s.error() == error::timed_out) { // QEMU does not signal the end of a byte that was refused
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t now, regs_.get(status));
      if ((now & refused) != 0)
        return reloco::unexpected(if_refused);
    }
    return reloco::unexpected(s.error());
  }
  [[nodiscard]] reloco::result<void> receive(reloco::span<std::byte> to) noexcept {
    // Reading a byte starts the next one, so what is to happen after that must be set before.
    RELOCO_RETURN_IF_ERROR(regs_.put(control, enable | master | (to.size() == 1 ? no_acknowledge : 0)));
    RELOCO_RETURN_IF_ERROR(regs_.get(data));
    for (std::size_t i = 0; i < to.size(); ++i) {
      RELOCO_RETURN_IF_ERROR(byte_done());
      if (i + 1 == to.size())
        RELOCO_RETURN_IF_ERROR(regs_.put(control, enable)); // stop, in place of another byte
      else if (i + 2 == to.size())
        RELOCO_RETURN_IF_ERROR(regs_.put(control, enable | master | no_acknowledge));
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t v, regs_.get(data));
      to[i] = static_cast<std::byte>(v & 0xFF);
    }
    return {};
  }

  detail::register_window<std::uint16_t, Env, Space> regs_;
  i2c_imx_options opts_;
};

} // namespace structo::hw
