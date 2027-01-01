// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file dp_aux.hpp
 * @brief The AUX channel of DisplayPort: the slow pair of wires over which a source reads and sets the registers of a
 * monitor (the DPCD), and reads its EDID.
 *
 * `aux_message` is one exchange of up to 16 bytes. It only makes requests and understands replies, and says what comes
 * next, so that it fits interrupts as well as loops. `dp_aux` does whole transfers with it and waits for them:
 *
 * @code
 * struct my_port {
 *   // Sends the request and gives the size of the reply, or error::timed_out if none came.
 *   reloco::result<std::size_t> exchange(reloco::span<const std::byte> request, reloco::span<std::byte> reply);
 *   void wait_us(std::uint32_t time);
 * };
 *
 * structo::display::dp_aux<my_port> aux(port);
 * const auto revision = aux.read_byte(structo::display::dpcd::revision);
 * aux.read_edid(0, block.as_span());
 * @endcode
 *
 * See docs/display.md.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::display {

/** @brief Addresses of registers in a monitor. */
namespace dpcd {
inline constexpr std::uint32_t revision = 0x000; ///< First of 16 bytes that say what the monitor can do.
inline constexpr std::uint32_t link_rate = 0x100;
inline constexpr std::uint32_t lane_count = 0x101;
inline constexpr std::uint32_t training_pattern = 0x102; ///< The levels of the four lanes follow.
inline constexpr std::uint32_t spread = 0x107;
inline constexpr std::uint32_t coding = 0x108;
inline constexpr std::uint32_t sink_count = 0x200; ///< First of 8 bytes about the state of the link.
inline constexpr std::uint32_t irq_vector = 0x201;
inline constexpr std::uint32_t lane_status = 0x202;
inline constexpr std::uint32_t power = 0x600;
inline constexpr std::uint32_t extended_revision = 0x2200; ///< The first 16 bytes again, for DisplayPort 1.3 and later.
} // namespace dpcd

/** @brief What to do after a reply, or after there was none. */
enum class aux_step : std::uint8_t {
  done,   ///< It worked. What was read is in `data()`.
  again,  ///< Send `request()` now.
  wait,   ///< Send `request()` after `aux_message::retry_us`, as the monitor is busy.
  failed, ///< The monitor refuses, or was busy for too long, or is not there: `why()`.
};

/** @brief One exchange on the AUX channel, with its retries. */
class aux_message {
public:
  /** Most bytes that one message carries. */
  static constexpr std::size_t max_data = 16;
  /** Most bytes of a request, and of a reply. */
  static constexpr std::size_t max_request = 20;
  static constexpr std::size_t max_reply = 17;
  /** How often a request is sent. The specification asks for 7 at least; some monitors need more when they wake up. */
  static constexpr std::uint8_t max_tries = 32;
  /** How long to wait for a busy monitor. */
  static constexpr std::uint32_t retry_us = 500;

  /** Reads @p size registers (1 to 16) from @p address on. */
  [[nodiscard]] static constexpr aux_message read(std::uint32_t address, std::size_t size) noexcept {
    return {native_read, address, limited(size)};
  }
  /** Writes registers from @p address on: the first 16 bytes of @p data, which must not be empty. */
  [[nodiscard]] static constexpr aux_message write(std::uint32_t address, reloco::span<const std::byte> data) noexcept {
    aux_message out(native_write, address, limited(data.size()));
    out.fill(data);
    return out;
  }
  /** Reads @p size bytes (1 to 16) from a device on the I2C bus in the monitor, and keeps the bus. */
  [[nodiscard]] static constexpr aux_message i2c_read(std::uint8_t device, std::size_t size) noexcept {
    return {static_cast<std::uint8_t>(i2c_read_code | keep_bus), device, limited(size)};
  }
  /** Writes to a device on the I2C bus, and keeps the bus. */
  [[nodiscard]] static constexpr aux_message i2c_write(std::uint8_t device,
                                                       reloco::span<const std::byte> data) noexcept {
    aux_message out(keep_bus, device, limited(data.size()));
    out.fill(data);
    return out;
  }
  /** Frees the I2C bus. */
  [[nodiscard]] static constexpr aux_message i2c_stop(std::uint8_t device) noexcept {
    return {i2c_read_code, device, 0};
  }

  /** What to send now. */
  [[nodiscard]] constexpr reloco::span<const std::byte> request() const noexcept RELOCO_LIFETIMEBOUND {
    const bool writes = (code_ & 1U) == 0 && !asks_;
    const std::size_t size = asks_ || size_ == 0 ? 3 : writes ? std::size_t{4} + size_ : std::size_t{4};
    return bytes_.as_span().first(size);
  }

  /** Takes the reply to `request()`, with its first byte, the code. */
  [[nodiscard]] constexpr aux_step reply(reloco::span<const std::byte> bytes) noexcept {
    if (bytes.empty())
      return try_again(reloco::error::protocol_error, aux_step::wait);
    const unsigned code = std::to_integer<unsigned>(bytes[0]);
    const unsigned native = code >> 4U & 3U;
    const unsigned i2c = code >> 6U;
    if (native == 2)
      return try_again(reloco::error::timed_out, aux_step::wait);
    if (native != 0)
      return fail(native == 1 ? reloco::error::io_error : reloco::error::protocol_error);
    const bool is_i2c = (code_ & 8U) == 0;
    if (is_i2c && i2c == 2) {
      ask();
      return try_again(reloco::error::timed_out, aux_step::wait);
    }
    if (is_i2c && i2c != 0)
      return fail(i2c == 1 ? reloco::error::io_error : reloco::error::protocol_error);

    const std::size_t got = bytes.size() - 1;
    if ((code_ & 1U) == 0) {
      // A device on the I2C bus that is still taking the bytes tells how many it has.
      if (is_i2c && got != 0 && std::to_integer<unsigned>(bytes[1]) < size_) {
        ask();
        return try_again(reloco::error::timed_out, aux_step::wait);
      }
      return aux_step::done;
    }
    if (size_ == 0)
      return aux_step::done;
    // Registers come all or not at all, but the I2C bus may give fewer bytes.
    if (got == 0 || got > size_ || (!is_i2c && got != size_))
      return try_again(reloco::error::protocol_error, aux_step::wait);
    for (std::size_t i = 0; i < got && i < max_data; ++i)
      bytes_[4 + i] = bytes[1 + i];
    got_ = static_cast<std::uint8_t>(got);
    return aux_step::done;
  }

  /** Call this if no reply came in 400 microseconds, or it was garbled. */
  [[nodiscard]] constexpr aux_step no_reply() noexcept { return try_again(reloco::error::timed_out, aux_step::again); }

  /** The bytes that were read: from the I2C bus maybe fewer than asked for, but at least one. */
  [[nodiscard]] constexpr reloco::span<const std::byte> data() const noexcept RELOCO_LIFETIMEBOUND {
    return bytes_.as_span().subspan(4, got_);
  }

  /** Why it failed: `io_error` if the monitor refused, `timed_out` if it was busy or silent, `protocol_error`. */
  [[nodiscard]] constexpr reloco::error why() const noexcept { return why_; }

private:
  static constexpr std::uint8_t i2c_read_code = 1;
  static constexpr std::uint8_t i2c_status_code = 2;
  static constexpr std::uint8_t keep_bus = 4;
  static constexpr std::uint8_t native_write = 8;
  static constexpr std::uint8_t native_read = 9;

  [[nodiscard]] static constexpr std::uint8_t limited(std::size_t size) noexcept {
    return static_cast<std::uint8_t>(size > max_data ? max_data : size);
  }

  constexpr aux_message(std::uint8_t code, std::uint32_t address, std::uint8_t size) noexcept
      : size_(size), code_(code) {
    bytes_[0] = static_cast<std::byte>(static_cast<unsigned>(code) << 4U | (address >> 16U & 0xFU));
    bytes_[1] = static_cast<std::byte>(address >> 8U & 0xFFU);
    bytes_[2] = static_cast<std::byte>(address & 0xFFU);
    bytes_[3] = static_cast<std::byte>(size == 0 ? 0U : (size - 1U) & 0xFU);
  }

  constexpr void fill(reloco::span<const std::byte> data) noexcept {
    for (std::size_t i = 0; i < data.size() && i < max_data; ++i)
      bytes_[4 + i] = data[i];
  }

  /** From now on only asks how far a write on the I2C bus is, as the bytes must not be written twice. */
  constexpr void ask() noexcept {
    if ((code_ & 1U) != 0)
      return;
    asks_ = true;
    bytes_[0] = static_cast<std::byte>((i2c_status_code | keep_bus) << 4U);
  }

  [[nodiscard]] constexpr aux_step fail(reloco::error why) noexcept {
    why_ = why;
    return aux_step::failed;
  }

  [[nodiscard]] constexpr aux_step try_again(reloco::error why, aux_step how) noexcept {
    ++tries_;
    return tries_ >= max_tries ? fail(why) : how;
  }

  reloco::array<std::byte, max_request> bytes_{};
  reloco::error why_ = reloco::error::timed_out;
  std::uint8_t size_;
  std::uint8_t got_ = 0;
  std::uint8_t code_;
  std::uint8_t tries_ = 0;
  bool asks_ = false;
};

/** @brief Whole transfers over the AUX channel. They return when they are done: 16 bytes need about 0.2 ms, and a
 * monitor that is not there about 13 ms.
 *
 * @tparam Port Has `exchange()` and `wait_us()`, as shown at the top of this file. */
template <typename Port> class RELOCO_POINTER dp_aux {
public:
  constexpr explicit dp_aux(Port &port RELOCO_LIFETIMEBOUND) noexcept : port_(port) {}

  /** Reads registers from @p address on. */
  [[nodiscard]] reloco::result<void> read(std::uint32_t address, reloco::span<std::byte> out) noexcept {
    while (!out.empty()) {
      aux_message m = aux_message::read(address, out.size());
      const auto ok = run(m);
      if (!ok)
        return reloco::unexpected(ok.error());
      const std::size_t n = take(m, out);
      out = out.subspan(n);
      address += static_cast<std::uint32_t>(n);
    }
    return {};
  }

  /** Reads one register. */
  [[nodiscard]] reloco::result<std::uint8_t> read_byte(std::uint32_t address) noexcept {
    reloco::array<std::byte, 1> out{};
    const auto ok = read(address, out.as_span());
    if (!ok)
      return reloco::unexpected(ok.error());
    return std::to_integer<std::uint8_t>(out[0]);
  }

  /** Writes registers from @p address on. Up to 16 change at once. */
  [[nodiscard]] reloco::result<void> write(std::uint32_t address, reloco::span<const std::byte> data) noexcept {
    while (!data.empty()) {
      const std::size_t n = data.size() < aux_message::max_data ? data.size() : aux_message::max_data;
      aux_message m = aux_message::write(address, data);
      const auto ok = run(m);
      if (!ok)
        return reloco::unexpected(ok.error());
      data = data.subspan(n);
      address += static_cast<std::uint32_t>(n);
    }
    return {};
  }

  /** Writes one register. */
  [[nodiscard]] reloco::result<void> write_byte(std::uint32_t address, std::uint8_t value) noexcept {
    const reloco::array<std::byte, 1> data{{static_cast<std::byte>(value)}};
    return write(address, data.as_span());
  }

  /** Reads block @p number of the EDID, which has 128 bytes, into @p out. */
  [[nodiscard]] reloco::result<void> read_edid(std::uint8_t number, reloco::span<std::byte> out) noexcept {
    if (out.size() != 128)
      return reloco::unexpected(reloco::error::invalid_argument);
    const auto ok = edid_block(number, out);
    // The bus is freed after an error too, and nothing more can be done if that fails.
    aux_message stop = aux_message::i2c_stop(edid_device);
    const auto stopped = run(stop);
    if (!ok)
      return reloco::unexpected(ok.error());
    static_cast<void>(stopped);
    return {};
  }

  /** Sends @p m until it is done or has failed. */
  [[nodiscard]] reloco::result<void> run(aux_message &m) noexcept {
    reloco::array<std::byte, aux_message::max_reply> reply{};
    for (;;) {
      const auto size = port_.exchange(m.request(), reply.as_span());
      if (!size && size.error() != reloco::error::timed_out)
        return reloco::unexpected(size.error()); // the hardware, not the monitor
      const aux_step next =
          size && *size <= reply.size() ? m.reply(reloco::span<const std::byte>(reply).first(*size)) : m.no_reply();
      if (next == aux_step::done)
        return {};
      if (next == aux_step::failed)
        return reloco::unexpected(m.why());
      if (next == aux_step::wait)
        port_.wait_us(aux_message::retry_us);
    }
  }

  /** The hardware. */
  [[nodiscard]] constexpr Port &port() noexcept RELOCO_LIFETIMEBOUND { return port_; }

private:
  static constexpr std::uint8_t edid_device = 0x50;
  static constexpr std::uint8_t segment_device = 0x30;

  /** Copies what @p m has read to the start of @p out. */
  static std::size_t take(const aux_message &m, reloco::span<std::byte> out) noexcept {
    const auto data = m.data();
    std::size_t i = 0;
    for (; i < data.size() && i < out.size(); ++i)
      out[i] = data[i];
    return i;
  }

  [[nodiscard]] reloco::result<void> i2c_byte(std::uint8_t device, std::uint8_t value) noexcept {
    const reloco::array<std::byte, 1> data{{static_cast<std::byte>(value)}};
    aux_message m = aux_message::i2c_write(device, data.as_span());
    return run(m);
  }

  [[nodiscard]] reloco::result<void> edid_block(std::uint8_t number, reloco::span<std::byte> out) noexcept {
    // Two blocks are a segment. Old monitors only have the first, and do not know the device that selects it.
    if (number > 1) {
      const auto ok = i2c_byte(segment_device, static_cast<std::uint8_t>(number >> 1U));
      if (!ok)
        return reloco::unexpected(ok.error());
    }
    const auto ok = i2c_byte(edid_device, (number & 1U) != 0 ? std::uint8_t{128} : std::uint8_t{0});
    if (!ok)
      return reloco::unexpected(ok.error());
    while (!out.empty()) {
      aux_message m = aux_message::i2c_read(edid_device, out.size());
      const auto got = run(m);
      if (!got)
        return reloco::unexpected(got.error());
      out = out.subspan(take(m, out));
    }
    return {};
  }

  Port &port_;
};

} // namespace structo::display
