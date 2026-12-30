// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file spi_ref.hpp
 * @brief `structo::hw::spi_ref`: a type-erased, non-owning handle over one device on an SPI bus, and
 * `structo::hw::spi_device`: a controller, together with how it talks to that device.
 *
 * @code
 * structo::hw::spi_cadence<my_env> controller(regs, env, opts);
 * structo::hw::spi_device flash(controller, {0, 0, 25'000'000}); // chip select, mode, clock
 * structo::hw::spi_ref spi(flash);
 *
 * reloco::array<std::byte, 1> read_id{std::byte{0x9F}};
 * reloco::array<std::byte, 3> id;
 * RELOCO_RETURN_IF_ERROR(spi.write_read(read_id, id));
 * @endcode
 *
 * | Controller | |
 * |---|---|
 * | `spi_gpio.hpp` | four pins, on any board |
 * | `spi_designware.hpp` | Synopsys DesignWare SSI, in many Arm, RISC-V and x86 SoCs |
 * | `spi_cadence.hpp` | Cadence, in Xilinx' Zynq, ZynqMP and Versal |
 * | `spi_sifive.hpp` | SiFive's SoCs |
 *
 * All wait for the end of the transfer, use one data line in each direction, and send the highest bit first. Several
 * devices may share a controller, but only one thread may use it at a time.
 *
 * ## Customization point: `spi_traits<Backend>`
 *
 * @code
 * template <> struct structo::hw::spi_traits<my_device> {
 *   static reloco::result<void> try_transfer(my_device &, const structo::hw::spi_transfer &) noexcept;
 * };
 * @endcode
 *
 * A controller for `spi_device` is a class with `transfer(const spi_config &, const spi_transfer &)`.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/static_ref.hpp>
#include <reloco/value_ptr.hpp>
#include <structo/detail/erased_context.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

namespace structo::hw {

/**
 * @brief One transfer, during which the device is selected: `command` is written, then `out`, then `in` is read. Any of
 * them may be empty. With `duplex`, `in` is read while `out` is written, and must have the same size.
 *
 * With `waits`, the device may ask for time after the command, as TPMs do: bytes are read until one has bit 0 set,
 * beginning with the one that comes in with the last byte of the command (8 at most). A backend that cannot keep the
 * device selected meanwhile refuses that with `error::unsupported_operation`.
 */
struct RELOCO_POINTER spi_transfer {
  reloco::span<const std::byte> command{};
  reloco::span<const std::byte> out{};
  reloco::span<std::byte> in{};
  bool duplex = false;
  bool waits = false;

  /** @brief How many bytes go over the bus. */
  [[nodiscard]] std::size_t size() const noexcept { return command.size() + out.size() + (duplex ? 0 : in.size()); }
  /** @brief Byte @p i for the device; zeros while there is only something to read. */
  [[nodiscard]] std::uint8_t sent(std::size_t i) const noexcept {
    if (i < command.size())
      return std::to_integer<std::uint8_t>(command[i]);
    i -= command.size();
    return i < out.size() ? std::to_integer<std::uint8_t>(out[i]) : std::uint8_t{0};
  }
  /** @brief What came from the device with byte @p i. */
  void received(std::size_t i, std::uint8_t v) const noexcept {
    const std::size_t first = command.size() + (duplex ? 0 : out.size());
    if (i >= first && i - first < in.size())
      in[i - first] = std::byte{v};
  }
};

/** @brief How to talk to a device. */
struct spi_config {
  std::uint8_t chip_select = 0;
  std::uint8_t mode = 0;        ///< 0 to 3: bit 1 is the clock's polarity, bit 0 its phase.
  std::uint32_t hz = 1'000'000; ///< The highest clock it takes.
};

/** @brief A controller and the configuration of one device behind it. */
template <typename Controller> class RELOCO_POINTER spi_device {
public:
  spi_device(Controller &controller RELOCO_LIFETIMEBOUND, const spi_config &config) noexcept
      : controller_(controller), config_(config) {}

  [[nodiscard]] reloco::result<void> transfer(const spi_transfer &t) noexcept {
    return controller_.transfer(config_, t);
  }

private:
  Controller &controller_;
  spi_config config_;
};

template <typename Backend> struct spi_traits;
template <typename Controller> struct spi_traits<spi_device<Controller>> {
  [[nodiscard]] static reloco::result<void> try_transfer(spi_device<Controller> &d, const spi_transfer &t) noexcept {
    return d.transfer(t);
  }
};

namespace detail {
template <typename Backend, typename = void> struct has_spi_traits : std::false_type {};
template <typename Backend>
struct has_spi_traits<Backend, std::void_t<decltype(spi_traits<Backend>::try_transfer)>> : std::true_type {};

template <typename Controller, typename Env>
[[nodiscard]] reloco::result<void> pump_spi_bytes(Controller &c, const Env &env, const spi_transfer &t,
                                                  std::size_t depth, std::uint32_t timeout_ms) noexcept {
  const std::size_t all = t.size();
  std::size_t sent = 0, got = 0;
  std::uint64_t since = env.now_ms();
  while (got < all) {
    bool moved = false;
    while (sent < all && sent - got < depth) {
      RELOCO_RETURN_IF_ERROR(c.push(t.sent(sent)));
      ++sent;
      moved = true;
    }
    while (got < sent) {
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<std::uint8_t> v, c.pop());
      if (!v)
        break;
      t.received(got, *v);
      ++got;
      moved = true;
    }
    const std::uint64_t now = env.now_ms();
    if (moved)
      since = now;
    else if (now - since > timeout_ms)
      return reloco::unexpected(reloco::error::timed_out);
    else
      env.relax();
  }
  return {};
}

/**
 * @brief Runs @p t through a controller with FIFOs of @p depth bytes: `push(byte)` queues a byte, and `pop()` returns
 * what came in, if anything did. The FIFO is kept from running empty as far as the CPU can, but for `waits`.
 */
template <typename Controller, typename Env>
[[nodiscard]] reloco::result<void> pump_spi(Controller &c, const Env &env, const spi_transfer &t, std::size_t depth,
                                            std::uint32_t timeout_ms) noexcept {
  if (!t.waits)
    return pump_spi_bytes(c, env, t, depth, timeout_ms);
  reloco::array<std::byte, 8> answer{};
  const std::size_t n = t.command.size();
  if (n == 0 || n > answer.size())
    return reloco::unexpected(reloco::error::invalid_argument);
  RELOCO_RETURN_IF_ERROR(pump_spi_bytes(c, env, {{}, t.command, answer.as_span().first(n), true}, depth, timeout_ms));
  std::byte last = answer[n - 1];
  for (const std::uint64_t since = env.now_ms(); (last & std::byte{1}) == std::byte{0};) {
    if (env.now_ms() - since > timeout_ms)
      return reloco::unexpected(reloco::error::timed_out);
    RELOCO_RETURN_IF_ERROR(pump_spi_bytes(c, env, {{}, {}, answer.as_span().first(1)}, depth, timeout_ms));
    last = answer[0];
  }
  return pump_spi_bytes(c, env, {{}, t.out, t.in, t.duplex}, depth, timeout_ms);
}
} // namespace detail

/** @brief See the file comment. A default-constructed one fails with `error::unsupported_operation`. */
class RELOCO_POINTER spi_ref {
public:
  struct vtable {
    reloco::result<void> (*transfer)(void *ctx, const spi_transfer &t) noexcept {};
  };

  constexpr spi_ref() noexcept = default;

  template <typename Backend, std::enable_if_t<detail::has_spi_traits<Backend>::value, int> = 0>
  constexpr explicit spi_ref(Backend &b RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ctx_(std::addressof(b)), vtbl_(reloco::static_ptr<const vtable>::template of<s_vtbl<Backend>>()) {}

  template <typename Backend, std::enable_if_t<!std::is_lvalue_reference_v<Backend>, int> = 0>
  spi_ref(Backend &&) = delete;

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return static_cast<bool>(vtbl_); }

  [[nodiscard]] reloco::result<void> transfer(const spi_transfer &t) const noexcept {
    if (!vtbl_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (t.duplex && t.in.size() != t.out.size())
      return reloco::unexpected(reloco::error::invalid_argument);
    return vtbl_->transfer(ctx_.get(), t);
  }
  [[nodiscard]] reloco::result<void> write(reloco::span<const std::byte> command,
                                           reloco::span<const std::byte> data = {}) const noexcept {
    return transfer({command, data, {}, false});
  }
  [[nodiscard]] reloco::result<void> write_read(reloco::span<const std::byte> command,
                                                reloco::span<std::byte> in) const noexcept {
    return transfer({command, {}, in, false});
  }
  /** @brief Writes @p out and reads @p in at the same time. */
  [[nodiscard]] reloco::result<void> exchange(reloco::span<const std::byte> out,
                                              reloco::span<std::byte> in) const noexcept {
    return transfer({{}, out, in, true});
  }

private:
  template <typename Backend> static reloco::result<void> transfer_entry(void *ctx, const spi_transfer &t) noexcept {
    return spi_traits<Backend>::try_transfer(::structo::detail::erased_as<Backend>(ctx), t);
  }
  template <typename Backend> static constexpr vtable s_vtbl{&transfer_entry<Backend>};

  reloco::value_ptr<void> ctx_{};
  reloco::static_ptr<const vtable> vtbl_{};
};

} // namespace structo::hw
