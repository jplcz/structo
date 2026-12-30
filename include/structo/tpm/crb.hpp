// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file crb.hpp
 * @brief `structo::tpm::crb<Env>`: sends commands to a TPM 2.0 through its Command Response Buffer, which the TPMs in
 * the firmware of PCs and QEMU's `tpm-crb` have (TCG PC Client Platform TPM Profile; "start method" 7 in ACPI's `TPM2`
 * table).
 *
 * @code
 * structo::tpm::crb<my_env> fifo(window, buffer_window, env); // both at 0xFED4'0000 and 0xFED4'0080 as a rule
 * @endcode
 *
 * `Env` has `now_ms()`, `barrier()` and `relax()`.
 */

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/hw/detail/register_window.hpp>
#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::tpm {

struct crb_options {
  std::uint32_t timeout_ms = 2'000;          ///< Of the interface.
  std::uint32_t command_timeout_ms = 60'000; ///< Of a command: creating an RSA key takes long.
};

/** @brief A transport for `tpm2`: locality 0, polled. Use it from one thread. */
template <typename Env, typename Space = device_io_space> class RELOCO_POINTER crb {
public:
  /**
   * @param regs The registers of locality 0.
   * @param buffer Where commands and responses go: the memory that the registers 0x5C and 0x68 have the address of,
   * which are the same place in most TPMs. Not cached.
   */
  crb(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, io_space_ref<Space> buffer RELOCO_LIFETIMEBOUND,
      const Env &env RELOCO_LIFETIMEBOUND, const crb_options &options = {}) noexcept
      : regs_(regs, env), buffer_(buffer), options_(options) {}

  /** @brief As `tis::transmit`. */
  [[nodiscard]] reloco::result<std::size_t> transmit(reloco::span<std::byte> buffer, std::size_t size) const noexcept {
    if (size < 10 || size > buffer.size())
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(regs_.put(locality_control, 1));
    RELOCO_RETURN_IF_ERROR(regs_.wait(
        locality_state,
        [](std::uint32_t v) noexcept { return v != 0xFFFF'FFFF && (v & (valid | assigned)) == (valid | assigned); },
        options_.timeout_ms));
    const auto r = exchange(buffer, size);
    const auto idle = request(go_idle);
    const auto left = regs_.put(locality_control, 2);
    if (r && !idle)
      return reloco::unexpected(idle.error());
    if (r && !left)
      return reloco::unexpected(left.error());
    return r;
  }

private:
  static constexpr std::uint64_t locality_state = 0x00, locality_control = 0x08, control_request = 0x40,
                                 control_status = 0x44, control_cancel = 0x48, control_start = 0x4C,
                                 command_size = 0x58, response_size = 0x64;
  static constexpr std::uint32_t valid = 0x80, assigned = 0x02, command_ready = 1, go_idle = 2;

  [[nodiscard]] reloco::result<void> request(std::uint32_t what) const noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.put(control_request, what));
    RELOCO_RETURN_IF_ERROR(
        regs_.wait(control_request, [what](std::uint32_t v) noexcept { return (v & what) == 0; }, options_.timeout_ms));
    return {};
  }
  [[nodiscard]] reloco::result<std::size_t> exchange(reloco::span<std::byte> buffer, std::size_t size) const noexcept {
    RELOCO_RETURN_IF_ERROR(request(command_ready));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t room, regs_.get(command_size));
    if (size > room)
      return reloco::unexpected(reloco::error::message_too_large);
    for (std::size_t i = 0; i < size; ++i)
      RELOCO_RETURN_IF_ERROR(
          buffer_.write(io_address<std::uint8_t, Space>{i}, std::to_integer<std::uint8_t>(buffer[i])));
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(regs_.put(control_start, 1));
    const auto done =
        regs_.wait(control_start, [](std::uint32_t v) noexcept { return v == 0; }, options_.command_timeout_ms);
    if (!done) {
      (void)regs_.put(control_cancel, 1); // so that it can take another one
      (void)regs_.wait(control_start, [](std::uint32_t v) noexcept { return v == 0; }, options_.timeout_ms);
      (void)regs_.put(control_cancel, 0);
      return reloco::unexpected(done.error());
    }
    regs_.env().barrier();
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t failed, regs_.get(control_status));
    if ((failed & 1) != 0)
      return reloco::unexpected(reloco::error::io_error);

    RELOCO_RETURN_IF_ERROR(receive(buffer, 0, 10));
    std::size_t all = 0;
    for (std::size_t i = 2; i < 6; ++i)
      all = (all << 8) | std::to_integer<std::size_t>(buffer[i]);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t longest, regs_.get(response_size));
    if (all < 10 || all > longest)
      return reloco::unexpected(reloco::error::io_error);
    if (all > buffer.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    RELOCO_RETURN_IF_ERROR(receive(buffer, 10, all));
    return all;
  }
  [[nodiscard]] reloco::result<void> receive(reloco::span<std::byte> to, std::size_t from,
                                             std::size_t end) const noexcept {
    for (std::size_t i = from; i < end; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t v, buffer_.read(io_address<std::uint8_t, Space>{i}));
      to[i] = std::byte{v};
    }
    return {};
  }

  hw::detail::register_window<std::uint32_t, Env, Space> regs_;
  io_space_ref<Space> buffer_;
  crb_options options_;
};

} // namespace structo::tpm
