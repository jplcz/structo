// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file smbus_ich.hpp
 * @brief `structo::arch::x86::smbus_ich<Env>`: the SMBus controller of Intel's PC chipsets since the ICH, for i386 and
 * x86-64: memory modules (SPD), sensors, clock chips.
 *
 * It is PCI function 00:1f.3 or 00:1f.4, class 0x0C05; BAR 4 has the first of its I/O ports.
 *
 * @code
 * structo::arch::x86::port_io_backend ports{};
 * structo::arch::x86::smbus_ich<my_env> bus(structo::io_space_ref<structo::port_io_space>(ports), base, env);
 * RELOCO_RETURN_IF_ERROR(bus.enable(pci::function(config, where))); // if the firmware has not
 * structo::hw::i2c_ref i2c(bus);
 * @endcode
 *
 * It knows the transfers of SMBus only: a command byte with up to two bytes of data, a byte or two in reply, or up to
 * 32 bytes from a device that counts by itself. Others fail with `error::unsupported_operation`; an `i2c_ref` tells the
 * limits. Firmware (ACPI, SMM) may use the controller at the same time; this takes and returns the semaphore for that.
 */

#include <structo/hw/detail/register_window.hpp>
#include <structo/hw/i2c_ref.hpp>
#include <structo/io_space_ref.hpp>
#include <structo/pci/function.hpp>

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::x86 {

template <typename Env> class RELOCO_POINTER smbus_ich {
public:
  /** @param base The first port. */
  smbus_ich(io_space_ref<port_io_space> ports RELOCO_LIFETIMEBOUND, std::uint16_t base,
            const Env &env RELOCO_LIFETIMEBOUND, std::uint32_t timeout_ms = 100) noexcept
      : ports_(ports, env), base_(base), timeout_ms_(timeout_ms) {}

  /** @brief Turns the controller on, in its PCI function. */
  [[nodiscard]] reloco::result<void> enable(const pci::function &fn) noexcept {
    constexpr std::uint16_t host_config = 0x40;
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t now, fn.read<std::uint8_t>(host_config));
    // Enabled, interrupts rather than SMIs, SMBus timing.
    RELOCO_RETURN_IF_ERROR(fn.write(host_config, static_cast<std::uint8_t>((now & ~0x06u) | 1u)));
    return fn.set_command(pci::command::io_space);
  }

  [[nodiscard]] std::size_t max_reply() const noexcept { return 32; }
  [[nodiscard]] std::size_t max_write() const noexcept { return 2; }

  [[nodiscard]] reloco::result<void> transfer(const hw::i2c_transfer &t) noexcept {
    RELOCO_RETURN_IF_ERROR(begin());
    const auto r = run(t);
    const auto ended = put(status, 0xFF); // also returns the semaphore
    return r ? ended : r;
  }

private:
  using error = reloco::error;

  static constexpr std::uint16_t status = 0, control = 2, command = 3, address = 4, data0 = 5, data1 = 6, block = 7,
                                 aux_control = 0xD;
  static constexpr std::uint32_t busy = 1u << 0, finished = 1u << 1, device_error = 1u << 2, bus_error = 1u << 3,
                                 failed = 1u << 4, in_use = 1u << 6, byte_done = 1u << 7;
  static constexpr std::uint32_t kill = 1u << 1, last_byte = 1u << 5, start = 1u << 6;
  enum class protocol : std::uint32_t { quick = 0, byte = 1, byte_data = 2, word_data = 3, i2c_read = 6 };

  [[nodiscard]] reloco::result<std::uint8_t> get(std::uint16_t reg) const noexcept { return ports_.get(base_ + reg); }
  [[nodiscard]] reloco::result<void> put(std::uint16_t reg, std::uint32_t v) const noexcept {
    return ports_.put(base_ + reg, v);
  }

  [[nodiscard]] reloco::result<void> begin() noexcept {
    // Reading takes the semaphore: it is ours if it was 0.
    RELOCO_RETURN_IF_ERROR(
        ports_.wait(base_ + status, [](std::uint32_t s) noexcept { return (s & (in_use | busy)) == 0; }, timeout_ms_));
    RELOCO_RETURN_IF_ERROR(put(status, 0xFFu & ~in_use));
    return put(aux_control, 0);
  }

  [[nodiscard]] reloco::result<void> run(const hw::i2c_transfer &t) noexcept {
    const std::size_t written = t.written(), wanted = t.reply.size();
    const std::uint32_t to = static_cast<std::uint32_t>(t.address) << 1, from = to | 1;
    if (written != 0)
      RELOCO_RETURN_IF_ERROR(put(command, t.out(0)));
    if (wanted == 0) {
      if (written > 3)
        return reloco::unexpected(error::unsupported_operation);
      if (written > 1)
        RELOCO_RETURN_IF_ERROR(put(data0, t.out(1)));
      if (written > 2)
        RELOCO_RETURN_IF_ERROR(put(data1, t.out(2)));
      RELOCO_RETURN_IF_ERROR(put(address, to));
      return go(static_cast<protocol>(written));
    }
    if (written == 1 && wanted > 2)
      return read_block(t);
    if (wanted > 2 || written > 1 || (written == 0 && wanted != 1))
      return reloco::unexpected(error::unsupported_operation);
    RELOCO_RETURN_IF_ERROR(put(address, from));
    RELOCO_RETURN_IF_ERROR(go(written == 0 ? protocol::byte : wanted == 1 ? protocol::byte_data : protocol::word_data));
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t first, get(data0));
    t.reply[0] = std::byte{first};
    if (wanted == 2) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t second, get(data1));
      t.reply[1] = std::byte{second};
    }
    return {};
  }

  [[nodiscard]] static reloco::result<void> check(std::uint32_t s) noexcept {
    if ((s & device_error) != 0) // no acknowledge, of the address most of the time
      return reloco::unexpected(error::not_found);
    if ((s & bus_error) != 0)
      return reloco::unexpected(error::busy);
    return (s & failed) != 0 ? reloco::unexpected(error::io_error) : reloco::result<void>();
  }
  [[nodiscard]] reloco::result<std::uint32_t> wait(std::uint32_t any) noexcept {
    const auto s = ports_.wait(
        base_ + status,
        [any](std::uint32_t v) noexcept { return (v & (any | device_error | bus_error | failed)) != 0; }, timeout_ms_);
    if (!s) {
      (void)put(control, kill);
      (void)put(control, 0);
      return reloco::unexpected(s.error());
    }
    RELOCO_RETURN_IF_ERROR(check(*s));
    return std::uint32_t{*s};
  }

  [[nodiscard]] reloco::result<void> go(protocol p) noexcept {
    RELOCO_RETURN_IF_ERROR(put(control, static_cast<std::uint32_t>(p) << 2 | start));
    RELOCO_RETURN_IF_ERROR(wait(finished));
    return {};
  }

  /** Reads byte by byte: the only transfer that can be ended after any number of them. */
  [[nodiscard]] reloco::result<void> read_block(const hw::i2c_transfer &t) noexcept {
    const std::size_t n = t.reply.size();
    if (n > max_reply())
      return reloco::unexpected(error::unsupported_operation);
    constexpr std::uint32_t read = static_cast<std::uint32_t>(protocol::i2c_read) << 2;
    RELOCO_RETURN_IF_ERROR(put(data1, t.out(0))); // where this transfer has its command
    // Newer chipsets that write-protect memory modules refuse this without the read bit; for others it is ignored.
    RELOCO_RETURN_IF_ERROR(put(address, (static_cast<std::uint32_t>(t.address) << 1) | 1));
    RELOCO_RETURN_IF_ERROR(put(control, read | start));
    for (std::size_t i = 0; i < n; ++i) {
      RELOCO_RETURN_IF_ERROR(wait(byte_done | finished));
      if (i + 2 == n)
        RELOCO_RETURN_IF_ERROR(put(control, read | last_byte));
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t v, get(block));
      t.reply[i] = std::byte{v};
      RELOCO_RETURN_IF_ERROR(put(status, byte_done)); // goes on with the next one
    }
    RELOCO_RETURN_IF_ERROR(wait(finished));
    return {};
  }

  hw::detail::register_window<std::uint8_t, Env, port_io_space> ports_;
  std::uint16_t base_;
  std::uint32_t timeout_ms_;
};

} // namespace structo::arch::x86
