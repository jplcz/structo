// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file i2c_designware.hpp
 * @brief `structo::hw::i2c_designware<Env>`: Synopsys' DesignWare I2C controller, which is in SoCs of every
 * architecture: Rockchip, HiSilicon, StarFive, Intel's and AMD's laptops and servers, the Raspberry Pi 5 and RP2040.
 *
 * @code
 * structo::hw::i2c_designware_options opts;
 * opts.input_hz = 100'000'000;
 * structo::hw::i2c_designware<my_env> bus(regs, env, opts); // env: now_ms() and relax()
 * @endcode
 *
 * The controller ends a transfer if it gets no new byte in time, so keep interrupts short while one runs. It cannot
 * address a device without a byte of data: to look for one, this reads a byte.
 */

#include "detail/register_window.hpp"
#include "i2c_ref.hpp"

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

struct i2c_designware_options {
  std::uint32_t input_hz = 100'000'000; ///< The controller's clock.
  std::uint32_t bus_hz = 100'000;       ///< Up to 1 MHz.
  std::uint32_t timeout_ms = 50;        ///< Without any progress.
};

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER i2c_designware {
public:
  i2c_designware(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
                 const i2c_designware_options &opts = {}) noexcept
      : regs_(regs, env), opts_(opts) {}

  [[nodiscard]] reloco::result<void> transfer(const i2c_transfer &t) noexcept {
    RELOCO_RETURN_IF_ERROR(set_up(t.address));
    const auto r = run(t);
    const auto off = disable();
    return r ? off : r;
  }

private:
  using error = reloco::error;

  static constexpr std::uint64_t con = 0x00, tar = 0x04, data_cmd = 0x10, ss_hcnt = 0x14, ss_lcnt = 0x18,
                                 fs_hcnt = 0x1C, fs_lcnt = 0x20, intr_mask = 0x30, raw_intr = 0x34, clr_intr = 0x40,
                                 clr_abort = 0x54, enable = 0x6C, status = 0x70, txflr = 0x74, rxflr = 0x78,
                                 abort_source = 0x80, enable_status = 0x9C, comp_param = 0xF4, comp_type = 0xFC;
  static constexpr std::uint32_t cmd_read = 1u << 8, cmd_stop = 1u << 9, cmd_restart = 1u << 10;
  static constexpr std::uint32_t raw_abort = 1u << 6, raw_stop = 1u << 9;

  [[nodiscard]] reloco::result<void> disable() noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.put(enable, 0));
    RELOCO_RETURN_IF_ERROR(
        regs_.wait(enable_status, [](std::uint32_t v) noexcept { return (v & 1) == 0; }, opts_.timeout_ms));
    return {};
  }

  [[nodiscard]] reloco::result<void> set_up(std::uint8_t address) noexcept {
    if (depth_ == 0) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t type, regs_.get(comp_type));
      if (type != 0x4457'0140)
        return reloco::unexpected(error::not_found);
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t params, regs_.get(comp_param));
      const std::uint32_t receive = ((params >> 8) & 0xFF) + 1, send = ((params >> 16) & 0xFF) + 1;
      depth_ = params == 0 ? 8 : receive < send ? receive : send; // some integrators leave the register out
    }
    RELOCO_RETURN_IF_ERROR(disable());
    // The clock is low for 60 % of the time or more, as fast mode wants it.
    const std::uint64_t period = std::uint64_t{opts_.input_hz} / (opts_.bus_hz == 0 ? 100'000 : opts_.bus_hz) + 1;
    const auto high = static_cast<std::uint32_t>(period * 2 / 5), low = static_cast<std::uint32_t>(period - high);
    const bool standard = opts_.bus_hz <= 100'000;
    RELOCO_RETURN_IF_ERROR(regs_.put(standard ? ss_hcnt : fs_hcnt, high < 6 ? 6 : high));
    RELOCO_RETURN_IF_ERROR(regs_.put(standard ? ss_lcnt : fs_lcnt, low < 8 ? 8 : low));
    // Master, 7-bit addresses, repeated starts, no slave.
    RELOCO_RETURN_IF_ERROR(regs_.put(con, 1u | (standard ? 1u : 2u) << 1 | 1u << 5 | 1u << 6));
    RELOCO_RETURN_IF_ERROR(regs_.put(tar, address));
    RELOCO_RETURN_IF_ERROR(regs_.put(intr_mask, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(enable, 1));
    RELOCO_RETURN_IF_ERROR(regs_.get(clr_intr));
    return {};
  }

  [[nodiscard]] reloco::result<void> run(const i2c_transfer &t) noexcept {
    const std::size_t writes = t.written();
    const std::size_t reads = writes == 0 && t.reply.empty() ? 1 : t.reply.size();
    const std::size_t all = reloco::saturating_sum(writes, reads);
    std::size_t asked = 0, got = 0;
    std::uint64_t since = regs_.env().now_ms();
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t raw, regs_.get(raw_intr));
      if ((raw & raw_abort) != 0)
        return aborted();
      bool moved = false;
      RELOCO_ASSIGN_OR_RETURN(std::uint32_t waiting, regs_.get(rxflr));
      for (; waiting != 0 && got < reads; --waiting, ++got) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.get(data_cmd));
        if (got < t.reply.size())
          t.reply[got] = static_cast<std::byte>(v & 0xFF);
        moved = true;
      }
      RELOCO_ASSIGN_OR_RETURN(std::uint32_t queued, regs_.get(txflr));
      // What is asked for must also fit in when it arrives.
      while (asked < all && queued < depth_ && (asked < writes || asked - writes - got < depth_)) {
        std::uint32_t v = asked < writes ? t.out(asked) : cmd_read;
        if (asked == writes && writes != 0)
          v |= cmd_restart;
        if (asked + 1 == all)
          v |= cmd_stop;
        RELOCO_RETURN_IF_ERROR(regs_.put(data_cmd, v));
        ++asked;
        ++queued;
        moved = true;
      }
      if (asked == all && got == reads && (raw & raw_stop) != 0)
        return {};
      const std::uint64_t now = regs_.env().now_ms();
      if (moved)
        since = now;
      else if (now - since > opts_.timeout_ms)
        return reloco::unexpected(error::timed_out);
      else
        regs_.env().relax();
    }
  }

  [[nodiscard]] reloco::result<void> aborted() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t source, regs_.get(abort_source));
    RELOCO_RETURN_IF_ERROR(regs_.get(clr_abort));
    if ((source & 1) != 0) // the address was not acknowledged
      return reloco::unexpected(error::not_found);
    return reloco::unexpected((source & (1u << 12)) != 0 ? error::busy : error::io_error);
  }

  detail::register_window<std::uint32_t, Env, Space> regs_;
  i2c_designware_options opts_;
  std::uint32_t depth_ = 0;
};

} // namespace structo::hw
