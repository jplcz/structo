// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// The model of a DisplayPort monitor, with the faults of real ones, for the tests of the AUX channel and of the link.
// It answers requests, has registers and an EDID, and sees its link only if the source sends with the right levels.

#include <structo/display/dp_aux.hpp>
#include <structo/display/dp_link.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/vector.hpp>

#include <cstddef>
#include <cstdint>

namespace structo_test {

/** What a lane needs before the monitor understands it. */
struct dp_lane_model {
  std::uint8_t swing = 0;     ///< Least level at which it finds the clock.
  std::uint8_t pre = 0;       ///< Least pre-emphasis at which it finds the symbols.
  std::uint8_t max_rate = 30; ///< Fastest rate that the wires stand.
};

/** A monitor, and the part of the source that sends to it. */
struct dp_monitor {
  reloco::array<std::byte, 0x700> registers{};
  reloco::array<std::byte, 16> extended{};
  reloco::array<std::byte, 512> edid{};
  reloco::array<dp_lane_model, 4> lanes{};

  // Faults.
  bool plugged = true;
  unsigned defers = 0;        ///< So many requests are put off first.
  unsigned i2c_defers = 0;    ///< So many requests to the I2C bus.
  unsigned silent = 0;        ///< So many requests get no reply.
  bool partial_write = false; ///< The next write on the I2C bus takes a while.
  bool segments = true;       ///< Knows the device for more than two blocks.
  std::size_t i2c_chunk = 16; ///< Most bytes that a read on the I2C bus gives.
  bool align = true;          ///< The lanes can be aligned.

  // What was seen.
  unsigned requests = 0;
  unsigned status_requests = 0;
  unsigned stops = 0;
  std::uint32_t waited_us = 0;
  std::uint8_t segment = 0;
  std::uint8_t offset = 0;

  // The state of the sender.
  std::uint8_t rate = 0;
  std::uint8_t lane_count = 0;
  unsigned pattern = 0;
  unsigned links = 0; ///< How many were tried.
  reloco::array<std::uint8_t, 4> swing{};
  reloco::array<std::uint8_t, 4> pre{};

  /** A register. */
  [[nodiscard]] unsigned reg(std::size_t at) const { return std::to_integer<unsigned>(registers[at]); }
  void set(std::size_t at, unsigned v) { registers[at] = static_cast<std::byte>(v); }

  /** Whether the monitor and the sender agree on @p lane. */
  [[nodiscard]] bool has_clock(std::size_t lane) const {
    return lane < lane_count && reg(0x100) == rate && (reg(0x101) & 0x1FU) == lane_count &&
           rate <= lanes[lane].max_rate && swing[lane] >= lanes[lane].swing &&
           (reg(0x103 + lane) & 3U) == swing[lane] && (reg(0x103 + lane) >> 3U & 3U) == pre[lane];
  }

  /** Computes the registers that tell the state of the link. */
  void update_link() {
    const unsigned told = reg(0x102) & 0xFU;
    bool all = lane_count != 0;
    reloco::array<unsigned, 2> status{};
    reloco::array<unsigned, 2> wish{};
    for (std::size_t i = 0; i < 4 && i < lane_count; ++i) {
      const bool clock = has_clock(i) && (told == pattern);
      const bool symbols = clock && pre[i] >= lanes[i].pre && (pattern != 1);
      const unsigned s = (clock ? 1U : 0U) | (symbols ? 6U : 0U);
      status[i / 2] |= s << (4 * (i % 2));
      const unsigned w = lanes[i].swing | (clock ? unsigned{lanes[i].pre} << 2U : 0U);
      wish[i / 2] |= w << (4 * (i % 2));
      all = all && symbols;
    }
    for (std::size_t i = 0; i < 2; ++i) {
      set(0x202 + i, status[i]);
      set(0x206 + i, wish[i]);
    }
    set(0x204, all && align ? 1 : 0);
  }

  /** One exchange, as `dp_aux` wants it. */
  reloco::result<std::size_t> exchange(reloco::span<const std::byte> request, reloco::span<std::byte> reply) {
    ++requests;
    if (!plugged)
      return reloco::unexpected(reloco::error::timed_out);
    if (silent != 0) {
      --silent;
      return reloco::unexpected(reloco::error::timed_out);
    }
    const unsigned code = std::to_integer<unsigned>(request[0]) >> 4U;
    const std::uint32_t address = (std::to_integer<std::uint32_t>(request[0]) & 15U) << 16U |
                                  std::to_integer<std::uint32_t>(request[1]) << 8U |
                                  std::to_integer<std::uint32_t>(request[2]);
    const std::size_t size = request.size() < 4 ? 0 : std::to_integer<std::size_t>(request[3]) + 1;
    reply[0] = std::byte{0};
    if (defers != 0) {
      --defers;
      reply[0] = std::byte{0x20};
      return std::size_t{1};
    }
    if ((code & 8U) != 0)
      return native(code == 9, address, size, request, reply);
    return i2c(code, address, size, request, reply);
  }

  /** Time passes. */
  void wait_us(std::uint32_t time) { waited_us += time; }

  /** The sender, as `dp_link` wants it. */
  void set_link(std::uint8_t new_rate, std::uint8_t new_lanes) {
    rate = new_rate;
    lane_count = new_lanes;
    ++links;
  }
  void set_pattern(structo::display::dp_pattern p) { pattern = static_cast<unsigned>(p); }
  void set_level(std::uint8_t lane, structo::display::dp_level level) {
    swing[lane] = level.swing;
    pre[lane] = level.pre_emphasis;
  }

  /** Registers. */
  std::size_t native(bool reads, std::uint32_t address, std::size_t size, reloco::span<const std::byte> request,
                     reloco::span<std::byte> reply) {
    const bool again = address >= 0x2200 && size <= 0x2210 - address;
    if (!again && (address >= registers.size() || size > registers.size() - address)) {
      reply[0] = std::byte{0x10};
      return 1;
    }
    if (reads) {
      update_link();
      for (std::size_t i = 0; i < size; ++i)
        reply[1 + i] = again ? extended[address - 0x2200 + i] : registers[address + i];
      return 1 + size;
    }
    for (std::size_t i = 0; i < size; ++i) {
      if (address + i == 0x201)
        set(0x201, reg(0x201) & ~std::to_integer<unsigned>(request[4 + i])); // ones are cleared
      else
        registers[address + i] = request[4 + i];
    }
    return 1;
  }

  /** The bus with the EDID. */
  std::size_t i2c(unsigned code, std::uint32_t address, std::size_t size, reloco::span<const std::byte> request,
                  reloco::span<std::byte> reply) {
    if ((code & 3U) == 2) {
      ++status_requests;
      return 1;
    }
    if (size == 0) {
      stops += (code & 4U) == 0 ? 1 : 0;
      segment = (code & 4U) == 0 ? std::uint8_t{0} : segment;
      return 1;
    }
    if (address == 0x30 ? !segments : address != 0x50) {
      reply[0] = std::byte{0x40};
      return 1;
    }
    if ((code & 1U) == 0) {
      (address == 0x30 ? segment : offset) = std::to_integer<std::uint8_t>(request[4]);
      if (partial_write) {
        partial_write = false;
        reply[1] = std::byte{0};
        return 2;
      }
    }
    if (i2c_defers != 0) {
      --i2c_defers;
      reply[0] = std::byte{0x80};
      return 1;
    }
    if ((code & 1U) == 0)
      return 1;
    const std::size_t n = size < i2c_chunk ? size : i2c_chunk;
    for (std::size_t i = 0; i < n; ++i) {
      reply[1 + i] = edid[(segment * std::size_t{256} + offset) % edid.size()];
      ++offset;
    }
    return 1 + n;
  }
};

} // namespace structo_test
