// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file tis.hpp
 * @brief `structo::tpm::tis<Registers, Env>`: sends commands to a TPM 2.0 through its FIFO, which discrete chips and
 * QEMU's `tpm-tis` have (TCG PC Client Platform TPM Profile, and the profile for I2C).
 *
 * | Registers | Where the TPM is |
 * |---|---|
 * | `tis_mmio<Space>` | in memory: 0xFED4'0000 on a PC, or where the device tree has `tcg,tpm-tis-mmio` |
 * | `tis_spi` | on an SPI bus: `tcg,tpm_tis-spi`. The controller must keep the chip selected while it waits
 * (`spi_transfer::waits`) | | `tis_i2c<Env>` | on an I2C bus: `tcg,tpm-tis-i2c`, address 0x2E |
 *
 * @code
 * structo::tpm::tis_mmio<structo::device_io_space> regs(window); // 20 KiB from the TPM's address on
 * structo::tpm::tis<decltype(regs), my_env> fifo(regs, env);
 * reloco::array<std::byte, 1024> buffer;
 * structo::tpm::tpm2 tpm(fifo, buffer); // tpm2.hpp
 * @endcode
 *
 * `Env` is a clock and a pause, as for the other drivers: `now_ms()` and `relax()`.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <structo/hw/i2c_ref.hpp>
#include <structo/hw/spi_ref.hpp>
#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::tpm {

/** @brief A TPM's registers in memory. */
template <typename Space> class RELOCO_POINTER tis_mmio {
public:
  explicit tis_mmio(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND) noexcept : regs_(regs) {}

  [[nodiscard]] reloco::result<void> read(std::uint32_t reg, reloco::span<std::byte> out) const noexcept {
    for (std::size_t i = 0; i < out.size(); ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t v, regs_.read(io_address<std::uint8_t, Space>{at(reg, i)}));
      out[i] = std::byte{v};
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> write(std::uint32_t reg, reloco::span<const std::byte> in) const noexcept {
    for (std::size_t i = 0; i < in.size(); ++i)
      RELOCO_RETURN_IF_ERROR(
          regs_.write(io_address<std::uint8_t, Space>{at(reg, i)}, std::to_integer<std::uint8_t>(in[i])));
    return {};
  }

private:
  /** The FIFO is one place; the bytes of a register follow each other. */
  [[nodiscard]] static std::uint64_t at(std::uint32_t reg, std::size_t i) noexcept {
    return (reg & 0xFFF) == 0x24 ? reg : reg + i;
  }
  io_space_ref<Space> regs_;
};

/** @brief A TPM's registers behind SPI. Mode 0, 24 MHz at most. */
class RELOCO_POINTER tis_spi {
public:
  explicit tis_spi(hw::spi_ref spi RELOCO_LIFETIMEBOUND) noexcept : spi_(spi) {}

  [[nodiscard]] reloco::result<void> read(std::uint32_t reg, reloco::span<std::byte> out) const noexcept {
    while (!out.empty()) {
      const std::size_t n = out.size() < 64 ? out.size() : 64;
      const auto head = header(0x80, reg, n);
      RELOCO_RETURN_IF_ERROR(spi_.transfer({head.as_span(), {}, out.first(n), false, true}));
      out = out.subspan(n);
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> write(std::uint32_t reg, reloco::span<const std::byte> in) const noexcept {
    while (!in.empty()) {
      const std::size_t n = in.size() < 64 ? in.size() : 64;
      const auto head = header(0, reg, n);
      RELOCO_RETURN_IF_ERROR(spi_.transfer({head.as_span(), in.first(n), {}, false, true}));
      in = in.subspan(n);
    }
    return {};
  }

private:
  [[nodiscard]] static reloco::array<std::byte, 4> header(std::uint32_t direction, std::uint32_t reg,
                                                          std::size_t n) noexcept {
    return {static_cast<std::byte>(direction | (n - 1)), std::byte{0xD4}, static_cast<std::byte>((reg >> 8) & 0xFF),
            static_cast<std::byte>(reg & 0xFF)};
  }
  hw::spi_ref spi_;
};

/** @brief A TPM's registers behind I2C. While it is busy it does not answer: this tries again, for up to 100 ms. */
template <typename Env> class RELOCO_POINTER tis_i2c {
public:
  tis_i2c(hw::i2c_ref i2c RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
          std::uint8_t address = 0x2E) noexcept
      : i2c_(i2c), env_(env), address_(address) {}

  [[nodiscard]] reloco::result<void> read(std::uint32_t reg, reloco::span<std::byte> out) const noexcept {
    const auto r = translate(reg);
    // Two transfers: some chips want time between the number of the register and its value.
    RELOCO_RETURN_IF_ERROR(insist({address_, r.as_span(), {}, {}}));
    return insist({address_, {}, {}, out});
  }
  [[nodiscard]] reloco::result<void> write(std::uint32_t reg, reloco::span<const std::byte> in) const noexcept {
    const auto r = translate(reg);
    return insist({address_, r.as_span(), in, {}});
  }

private:
  /** The registers have other numbers here, and the locality one of its own, which is 0 after a reset. */
  [[nodiscard]] static reloco::array<std::byte, 1> translate(std::uint32_t reg) noexcept {
    return {static_cast<std::byte>(reg == 0 ? 0x04 : reg == 0xF00 ? 0x48 : reg & 0xFF)};
  }
  [[nodiscard]] reloco::result<void> insist(const hw::i2c_transfer &t) const noexcept {
    const std::uint64_t since = env_.now_ms();
    for (;;) {
      const auto r = i2c_.transfer(t);
      if (r || env_.now_ms() - since > 100)
        return r;
      env_.relax();
    }
  }

  hw::i2c_ref i2c_;
  const Env &env_;
  std::uint8_t address_;
};

struct tis_options {
  std::uint32_t timeout_ms = 2'000;          ///< Of the interface.
  std::uint32_t command_timeout_ms = 60'000; ///< Of a command: creating an RSA key takes long.
};

/** @brief A transport for `tpm2`: locality 0, polled. Use it from one thread. */
template <typename Registers, typename Env> class RELOCO_POINTER tis {
public:
  tis(const Registers &regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND,
      const tis_options &options = {}) noexcept
      : regs_(regs), env_(env), options_(options) {}

  /** @brief The vendor in the lower half and the device in the upper one, or `error::no_such_device`. */
  [[nodiscard]] reloco::result<std::uint32_t> id() const noexcept {
    reloco::array<std::byte, 4> v{};
    RELOCO_RETURN_IF_ERROR(regs_.read(did_vid, v));
    const std::uint32_t n = word(v);
    if (n == 0 || n == 0xFFFF'FFFF)
      return reloco::unexpected(reloco::error::no_such_device);
    return n;
  }

  /**
   * @brief Sends the first @p size bytes of @p buffer, waits for the answer, and puts it there. Returns its size, or
   * `error::timed_out`, `error::io_error`, or `error::capacity_exceeded` if it is longer than the buffer.
   */
  [[nodiscard]] reloco::result<std::size_t> transmit(reloco::span<std::byte> buffer, std::size_t size) const noexcept {
    if (size < 10 || size > buffer.size())
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(claim());
    const auto r = exchange(buffer, size);
    // Ends the command, whatever became of it.
    const auto ready = control(command_ready);
    const auto left = put_access(active);
    if (r && !ready)
      return reloco::unexpected(ready.error());
    if (r && !left)
      return reloco::unexpected(left.error());
    return r;
  }

private:
  static constexpr std::uint32_t access = 0x00, status = 0x18, fifo = 0x24, did_vid = 0xF00;
  static constexpr std::uint8_t valid = 0x80, active = 0x20, request = 0x02;                           // access
  static constexpr std::uint8_t command_ready = 0x40, go = 0x20, data_available = 0x10, expect = 0x08; // status

  [[nodiscard]] static std::uint32_t word(const reloco::array<std::byte, 4> &v) noexcept {
    std::uint32_t n = 0;
    for (std::size_t i = 4; i-- > 0;)
      n = (n << 8) | std::to_integer<std::uint32_t>(v[i]);
    return n;
  }
  [[nodiscard]] reloco::result<void> put_access(std::uint8_t v) const noexcept {
    const reloco::array<std::byte, 1> b{std::byte{v}};
    return regs_.write(access, b);
  }
  /** Sets one of the bits that start something. The upper bytes of the register stay out of it. */
  [[nodiscard]] reloco::result<void> control(std::uint8_t v) const noexcept {
    const reloco::array<std::byte, 1> b{std::byte{v}};
    return regs_.write(status, b);
  }

  [[nodiscard]] reloco::result<void> claim() const noexcept {
    reloco::array<std::byte, 1> v{};
    RELOCO_RETURN_IF_ERROR(regs_.read(access, v));
    if (v[0] == std::byte{0xFF})
      return reloco::unexpected(reloco::error::no_such_device);
    RELOCO_RETURN_IF_ERROR(put_access(request));
    for (const std::uint64_t since = env_.now_ms();;) {
      const bool late = env_.now_ms() - since > options_.timeout_ms;
      RELOCO_RETURN_IF_ERROR(regs_.read(access, v));
      if ((std::to_integer<unsigned>(v[0]) & (valid | active)) == (valid | active))
        return {};
      if (late)
        return reloco::unexpected(reloco::error::timed_out);
      env_.relax();
    }
  }

  /** Waits until the bits of @p mask are @p value; returns how many bytes the FIFO takes or has. */
  [[nodiscard]] reloco::result<std::size_t> wait(std::uint32_t mask, std::uint32_t value, std::uint32_t timeout_ms,
                                                 bool with_room = false) const noexcept {
    for (const std::uint64_t since = env_.now_ms();;) {
      const bool late = env_.now_ms() - since > timeout_ms;
      reloco::array<std::byte, 4> v{};
      RELOCO_RETURN_IF_ERROR(regs_.read(status, v));
      const std::uint32_t s = word(v);
      const std::size_t burst = (s >> 8) & 0xFFFF;
      if ((s & mask) == value && (!with_room || burst != 0))
        return burst;
      if (late)
        return reloco::unexpected(reloco::error::timed_out);
      env_.relax();
    }
  }

  [[nodiscard]] reloco::result<std::size_t> exchange(reloco::span<std::byte> buffer, std::size_t size) const noexcept {
    RELOCO_RETURN_IF_ERROR(control(command_ready));
    RELOCO_RETURN_IF_ERROR(wait(command_ready, command_ready, options_.timeout_ms));
    // All but the last byte: until then the TPM has to expect more, and after it no more.
    RELOCO_RETURN_IF_ERROR(send(buffer.first(size - 1)));
    RELOCO_RETURN_IF_ERROR(expects(true));
    RELOCO_RETURN_IF_ERROR(send(buffer.subspan(size - 1, 1)));
    RELOCO_RETURN_IF_ERROR(expects(false));
    RELOCO_RETURN_IF_ERROR(control(go));
    RELOCO_RETURN_IF_ERROR(wait(valid | data_available, valid | data_available, options_.command_timeout_ms));

    RELOCO_RETURN_IF_ERROR(receive(buffer.first(10)));
    std::size_t all = 0;
    for (std::size_t i = 2; i < 6; ++i)
      all = (all << 8) | std::to_integer<std::size_t>(buffer[i]);
    if (all < 10)
      return reloco::unexpected(reloco::error::io_error);
    if (all > buffer.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    RELOCO_RETURN_IF_ERROR(receive(buffer.subspan(10, all - 10)));
    RELOCO_ASSIGN_OR_RETURN(const bool more, flag(data_available));
    if (more)
      return reloco::unexpected(reloco::error::io_error);
    return all;
  }
  [[nodiscard]] reloco::result<bool> flag(std::uint32_t bit) const noexcept {
    RELOCO_RETURN_IF_ERROR(wait(valid, valid, options_.timeout_ms));
    reloco::array<std::byte, 4> v{};
    RELOCO_RETURN_IF_ERROR(regs_.read(status, v));
    return (word(v) & bit) != 0;
  }
  [[nodiscard]] reloco::result<void> expects(bool more) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const bool does, flag(expect));
    if (does != more)
      return reloco::unexpected(reloco::error::io_error);
    return {};
  }
  [[nodiscard]] reloco::result<void> send(reloco::span<const std::byte> in) const noexcept {
    while (!in.empty()) {
      RELOCO_ASSIGN_OR_RETURN(const std::size_t burst, wait(0, 0, options_.timeout_ms, true));
      const std::size_t n = burst < in.size() ? burst : in.size();
      RELOCO_RETURN_IF_ERROR(regs_.write(fifo, in.first(n)));
      in = in.subspan(n);
    }
    return {};
  }
  [[nodiscard]] reloco::result<void> receive(reloco::span<std::byte> out) const noexcept {
    while (!out.empty()) {
      RELOCO_ASSIGN_OR_RETURN(const std::size_t burst,
                              wait(valid | data_available, valid | data_available, options_.timeout_ms, true));
      const std::size_t n = burst < out.size() ? burst : out.size();
      RELOCO_RETURN_IF_ERROR(regs_.read(fifo, out.first(n)));
      out = out.subspan(n);
    }
    return {};
  }

  const Registers &regs_;
  const Env &env_;
  tis_options options_;
};

} // namespace structo::tpm
