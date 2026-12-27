// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file i2c_ref.hpp
 * @brief `structo::hw::i2c_ref`: a type-erased, non-owning handle over an I2C bus, for the drivers of what is on it.
 *
 * @code
 * structo::hw::i2c_imx<my_env> bus(regs, env);
 * structo::hw::i2c_ref i2c(bus);
 *
 * reloco::array<std::byte, 1> reg{std::byte{0x0F}};
 * reloco::array<std::byte, 2> value;
 * RELOCO_RETURN_IF_ERROR(i2c.write_read(0x48, reg, value)); // writes the number of a register, then reads it
 * @endcode
 *
 * | Bus | |
 * |---|---|
 * | `i2c_gpio.hpp` | two pins, on any board |
 * | `i2c_designware.hpp` | Synopsys DesignWare, in many Arm, RISC-V and x86 SoCs |
 * | `i2c_imx.hpp` | NXP i.MX |
 * | `arch/x86/smbus_ich.hpp` | the SMBus of PCs |
 *
 * All wait for the end of the transfer. Several devices may share a bus, but only one thread may use it at a time.
 *
 * ## Customization point: `i2c_traits<Backend>`
 *
 * @code
 * template <> struct structo::hw::i2c_traits<my_bus> {
 *   static reloco::result<void> try_transfer(my_bus &, const structo::hw::i2c_transfer &) noexcept;
 *   static std::size_t max_reply(my_bus &) noexcept; // optional: the longest reply; no limit if it is missing
 *   static std::size_t max_write(my_bus &) noexcept; // optional: the most data after a command
 * };
 * @endcode
 *
 * A bus class that has `transfer()` itself needs no traits.
 */

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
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
 * @brief One transfer: `command` and `data` are written, one after the other, then, after a repeated start, `reply` is
 * read. Any of them may be empty; if all are, this only asks whether the device is there.
 */
struct RELOCO_POINTER i2c_transfer {
  std::uint8_t address = 0; ///< 7 bits, without the one for the direction.
  reloco::span<const std::byte> command{};
  reloco::span<const std::byte> data{};
  reloco::span<std::byte> reply{};

  [[nodiscard]] std::size_t written() const noexcept { return command.size() + data.size(); }
  /** @brief Byte @p i of what is written. */
  [[nodiscard]] std::uint8_t out(std::size_t i) const noexcept {
    return std::to_integer<std::uint8_t>(i < command.size() ? command[i] : data[i - command.size()]);
  }
};

/** @brief By default, a bus is a class with `transfer()`, and may have `max_reply()` and `max_write()`. */
template <typename Backend, typename = void> struct i2c_traits;

template <typename Backend>
struct i2c_traits<Backend,
                  std::void_t<decltype(std::declval<Backend &>().transfer(std::declval<const i2c_transfer &>()))>> {
  [[nodiscard]] static reloco::result<void> try_transfer(Backend &b, const i2c_transfer &t) noexcept {
    return b.transfer(t);
  }
  template <typename B = Backend> static auto max_reply(B &b) noexcept -> decltype(b.max_reply()) {
    return b.max_reply();
  }
  template <typename B = Backend> static auto max_write(B &b) noexcept -> decltype(b.max_write()) {
    return b.max_write();
  }
};

namespace detail {
template <typename Backend, typename = void> struct has_i2c_traits : std::false_type {};
template <typename Backend>
struct has_i2c_traits<Backend, std::void_t<decltype(i2c_traits<Backend>::try_transfer(
                                   std::declval<Backend &>(), std::declval<const i2c_transfer &>()))>>
    : std::true_type {};
template <typename Backend, typename = void> struct i2c_has_max_reply : std::false_type {};
template <typename Backend>
struct i2c_has_max_reply<Backend, std::void_t<decltype(i2c_traits<Backend>::max_reply(std::declval<Backend &>()))>>
    : std::true_type {};
template <typename Backend, typename = void> struct i2c_has_max_write : std::false_type {};
template <typename Backend>
struct i2c_has_max_write<Backend, std::void_t<decltype(i2c_traits<Backend>::max_write(std::declval<Backend &>()))>>
    : std::true_type {};
} // namespace detail

/** @brief See the file comment. A default-constructed one fails with `error::unsupported_operation`. */
class RELOCO_POINTER i2c_ref {
public:
  static constexpr std::size_t no_limit = ~std::size_t{0};

  struct vtable {
    reloco::result<void> (*transfer)(void *ctx, const i2c_transfer &t) noexcept {};
    std::size_t (*max_reply)(void *ctx) noexcept {};
    std::size_t (*max_write)(void *ctx) noexcept {};
  };

  constexpr i2c_ref() noexcept = default;

  template <typename Backend,
            std::enable_if_t<!std::is_same_v<Backend, i2c_ref> && !std::is_same_v<Backend, const i2c_ref> &&
                                 detail::has_i2c_traits<Backend>::value,
                             int> = 0>
  constexpr explicit i2c_ref(Backend &b RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ctx_(std::addressof(b)), vtbl_(reloco::static_ptr<const vtable>::template of<s_vtbl<Backend>>()) {}

  template <typename Backend, std::enable_if_t<!std::is_lvalue_reference_v<Backend>, int> = 0>
  i2c_ref(Backend &&) = delete;

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return static_cast<bool>(vtbl_); }

  /**
   * @brief `not_found` if no device answers at the address, `io_error` if it refuses a byte or the bus is stuck, `busy`
   * if another master was faster, `unsupported_operation` for what the bus controller cannot do.
   */
  [[nodiscard]] reloco::result<void> transfer(const i2c_transfer &t) const noexcept {
    if (!vtbl_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (t.address > 0x7F)
      return reloco::unexpected(reloco::error::invalid_argument);
    return vtbl_->transfer(ctx_.get(), t);
  }
  [[nodiscard]] reloco::result<void> write(std::uint8_t address, reloco::span<const std::byte> command,
                                           reloco::span<const std::byte> data = {}) const noexcept {
    return transfer({address, command, data, {}});
  }
  [[nodiscard]] reloco::result<void> write_read(std::uint8_t address, reloco::span<const std::byte> command,
                                                reloco::span<std::byte> reply) const noexcept {
    return transfer({address, command, {}, reply});
  }
  /** @brief Whether a device answers at @p address. */
  [[nodiscard]] reloco::result<bool> probe(std::uint8_t address) const noexcept {
    const auto r = transfer({address, {}, {}, {}});
    if (r)
      return true;
    return r.error() == reloco::error::not_found ? reloco::result<bool>(false) : reloco::unexpected(r.error());
  }

  /** @brief The longest reply of one transfer. */
  [[nodiscard]] std::size_t max_reply() const noexcept { return vtbl_ ? vtbl_->max_reply(ctx_.get()) : 0; }
  /** @brief The most `data` of one transfer. */
  [[nodiscard]] std::size_t max_write() const noexcept { return vtbl_ ? vtbl_->max_write(ctx_.get()) : 0; }

private:
  template <typename Backend> static reloco::result<void> transfer_entry(void *ctx, const i2c_transfer &t) noexcept {
    return i2c_traits<Backend>::try_transfer(::structo::detail::erased_as<Backend>(ctx), t);
  }
  template <typename Backend> static std::size_t max_reply_entry([[maybe_unused]] void *ctx) noexcept {
    if constexpr (detail::i2c_has_max_reply<Backend>::value)
      return i2c_traits<Backend>::max_reply(::structo::detail::erased_as<Backend>(ctx));
    else
      return no_limit;
  }
  template <typename Backend> static std::size_t max_write_entry([[maybe_unused]] void *ctx) noexcept {
    if constexpr (detail::i2c_has_max_write<Backend>::value)
      return i2c_traits<Backend>::max_write(::structo::detail::erased_as<Backend>(ctx));
    else
      return no_limit;
  }
  template <typename Backend>
  static constexpr vtable s_vtbl{&transfer_entry<Backend>, &max_reply_entry<Backend>, &max_write_entry<Backend>};

  reloco::value_ptr<void> ctx_{};
  reloco::static_ptr<const vtable> vtbl_{};
};

} // namespace structo::hw
