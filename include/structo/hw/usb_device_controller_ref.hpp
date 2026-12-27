// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file usb_device_controller_ref.hpp
 * @brief `structo::hw::usb_device_controller_ref`: a type-erased handle over a USB device controller, for boards that
 * are the device on the cable. `usb::usb_gadget` runs the protocol on top of it. C++20 only (empty otherwise).
 *
 * @code
 * template <> struct structo::hw::usb_device_traits<my_udc> {
 *   // Endpoints besides 0, per direction, and the fastest speed.
 *   static usb_device_limits limits(const my_udc &) noexcept;
 *   // Goes on the bus (pull-up on) and reports to `h` from then on, typically from the interrupt handler; disconnect()
 *   // leaves it, completes every transfer with `cancelled` and drops `h`.
 *   static reloco::result<void> connect(my_udc &, const usb_device_handlers &h) noexcept;
 *   static void disconnect(my_udc &) noexcept;
 *   // Answers to `address` once the status stage of the request in progress is over.
 *   static void set_address(my_udc &, std::uint8_t address) noexcept;
 *   // Starts an endpoint at DATA0 and not halted, and stops it (completing its transfer with `cancelled`).
 *   static reloco::result<void> open(my_udc &, const usb_pipe &) noexcept;
 *   static void close(my_udc &, const usb_pipe &) noexcept;
 *   // Halts an endpoint, or ends the halt and restarts it at DATA0. A transfer submitted meanwhile waits for the end.
 *   // Endpoint 0: refuses the request in progress; the next one ends it.
 *   static void set_halt(my_udc &, const usb_pipe &, bool halt) noexcept;
 *   static bool halted(const my_udc &, const usb_pipe &) noexcept;
 *   // Queues `t` on t.pipe (one per endpoint and direction) and later calls t.complete() exactly once.
 *   static reloco::result<void> submit(my_udc &, usb_transfer &t) noexcept;
 *   static void cancel(my_udc &, usb_transfer &t) noexcept;
 * };
 * @endcode
 *
 * Directions are named from the host's side, as in descriptors: `in` sends `t.buffer`, `out` receives into it. An `out`
 * transfer ends when the buffer is full or on a packet shorter than the maximum; `babble` if that packet does not fit.
 * An empty `in` transfer sends a packet without data.
 *
 * Endpoint 0: after a SETUP packet the device stack submits the data stage, if there is one, and then the status stage,
 * an empty transfer the other way. All go to pipes with `endpoint` 0 and the stage's `direction`. A new SETUP packet
 * completes whatever is left of the previous request with `cancelled` before it is reported, as a bus reset does with
 * every transfer; a reset also closes every endpoint but 0.
 */

#include "usb_transfer.hpp"

#if RELOCO_HAS_COROUTINES

#include <structo/detail/erased_context.hpp>

#include <reloco/ptr.hpp>
#include <reloco/static_ref.hpp>
#include <reloco/value_ptr.hpp>

#include <type_traits>

namespace structo::hw {

/** @brief What happened on the bus. */
enum class usb_bus_event : std::uint8_t {
  reset, ///< The host starts over; the speed is known.
  suspend,
  resume,
  disconnect, ///< The cable is out (if the board can tell).
};

/** @brief Where a device controller reports to. Both borrow their callables until `disconnect()`. */
struct RELOCO_POINTER usb_device_handlers {
  reloco::function_ref<void(const usb_setup_packet &)> setup;
  reloco::function_ref<void(usb_bus_event, usb_speed)> bus;
};

/** @brief What a device controller has. */
struct usb_device_limits {
  std::uint8_t in_endpoints = 0;
  std::uint8_t out_endpoints = 0;
  usb_speed max_speed = usb_speed::full;
};

/** @brief Opt-in customization point for a USB device controller; see the file-level docs. */
template <typename Backend> struct usb_device_traits;

namespace detail {
template <typename Backend, typename = void> struct has_usb_device_traits : std::false_type {};
template <typename Backend>
struct has_usb_device_traits<
    Backend, std::void_t<decltype(usb_device_traits<Backend>::limits), decltype(usb_device_traits<Backend>::connect),
                         decltype(usb_device_traits<Backend>::submit), decltype(usb_device_traits<Backend>::cancel)>>
    : std::true_type {};
} // namespace detail

/** @brief Type-erased, non-owning handle over a USB device controller. Unbound refs fail with
 * `error::unsupported_operation`. */
class RELOCO_POINTER usb_device_controller_ref {
public:
  struct vtable {
    usb_device_limits (*limits)(void *ctx) noexcept {};
    reloco::result<void> (*connect)(void *ctx, const usb_device_handlers &h) noexcept {};
    void (*disconnect)(void *ctx) noexcept {};
    void (*set_address)(void *ctx, std::uint8_t address) noexcept {};
    reloco::result<void> (*open)(void *ctx, const usb_pipe &p) noexcept {};
    void (*close)(void *ctx, const usb_pipe &p) noexcept {};
    void (*set_halt)(void *ctx, const usb_pipe &p, bool halt) noexcept {};
    bool (*halted)(void *ctx, const usb_pipe &p) noexcept {};
    reloco::result<void> (*submit)(void *ctx, usb_transfer &t) noexcept {};
    void (*cancel)(void *ctx, usb_transfer &t) noexcept {};
  };

  using transfer_awaiter = usb_transfer_awaiter<usb_device_controller_ref>;

  constexpr usb_device_controller_ref() noexcept = default;

  template <typename Backend, std::enable_if_t<detail::has_usb_device_traits<Backend>::value, int> = 0>
  constexpr explicit usb_device_controller_ref(Backend &b RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ctx_(reloco::ptr::cast<void>(reloco::ptr::cast_mut(reloco::ptr::from_ref(b)))),
        vtbl_(reloco::static_ptr<const vtable>::template of<s_vtbl<Backend>>()) {}

  template <typename Backend, std::enable_if_t<!std::is_lvalue_reference_v<Backend>, int> = 0>
  usb_device_controller_ref(Backend &&) = delete;

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return static_cast<bool>(vtbl_); }

  [[nodiscard]] usb_device_limits limits() const noexcept {
    return static_cast<bool>(vtbl_) ? vtbl_->limits(ctx_.get()) : usb_device_limits{};
  }
  /** @brief Goes on the bus; the controller keeps @p h until `disconnect()`. */
  [[nodiscard]] reloco::result<void> connect(const usb_device_handlers &h) const noexcept {
    if (!vtbl_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return vtbl_->connect(ctx_.get(), h);
  }
  void disconnect() const noexcept {
    if (static_cast<bool>(vtbl_))
      vtbl_->disconnect(ctx_.get());
  }
  void set_address(std::uint8_t address) const noexcept {
    if (static_cast<bool>(vtbl_))
      vtbl_->set_address(ctx_.get(), address);
  }
  [[nodiscard]] reloco::result<void> open(const usb_pipe &p) const noexcept {
    if (!vtbl_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return vtbl_->open(ctx_.get(), p);
  }
  void close(const usb_pipe &p) const noexcept {
    if (static_cast<bool>(vtbl_))
      vtbl_->close(ctx_.get(), p);
  }
  void set_halt(const usb_pipe &p, bool halt) const noexcept {
    if (static_cast<bool>(vtbl_))
      vtbl_->set_halt(ctx_.get(), p, halt);
  }
  [[nodiscard]] bool halted(const usb_pipe &p) const noexcept {
    return static_cast<bool>(vtbl_) && vtbl_->halted(ctx_.get(), p);
  }

  /** @brief Sends @p data to the host (a packet without data if it is empty). */
  [[nodiscard]] transfer_awaiter
  in(const usb_pipe &pipe,
     reloco::span<const std::uint8_t> data RELOCO_LIFETIMEBOUND) const noexcept RELOCO_LIFETIMEBOUND {
    usb_pipe p = pipe;
    p.direction = usb_direction::in;
    return transfer_awaiter{*this, p, usb_setup_packet{}, writable_view(data)};
  }
  /** @brief Receives from the host into @p buf, until it is full or a short packet ends the transfer. */
  [[nodiscard]] transfer_awaiter
  out(const usb_pipe &pipe, reloco::span<std::uint8_t> buf RELOCO_LIFETIMEBOUND) const noexcept RELOCO_LIFETIMEBOUND {
    usb_pipe p = pipe;
    p.direction = usb_direction::out;
    return transfer_awaiter{*this, p, usb_setup_packet{}, buf};
  }

  /** @brief What the awaiters use. */
  reloco::result<void> submit(usb_transfer &t) const noexcept {
    if (!vtbl_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return vtbl_->submit(ctx_.get(), t);
  }
  void cancel(usb_transfer &t) const noexcept {
    if (static_cast<bool>(vtbl_))
      vtbl_->cancel(ctx_.get(), t);
  }

private:
  // What an IN transfer sends, in the transfer's one buffer field.
  [[nodiscard]] static reloco::span<std::uint8_t>
  writable_view(reloco::span<const std::uint8_t> data RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("only in() passes a buffer here, for a transfer whose is_in() is true: a device controller's driver "
                  "writes a transfer's buffer only when not is_in(), so nothing writes through this view") {
      return reloco::span<std::uint8_t>(const_cast<std::uint8_t *>(data.data()), data.size());
    }
  }

  template <typename Backend> struct entries {
    using traits = usb_device_traits<Backend>;
    static Backend &self(void *c RELOCO_LIFETIMEBOUND) noexcept { return ::structo::detail::erased_as<Backend>(c); }
    static usb_device_limits limits(void *c) noexcept { return traits::limits(self(c)); }
    static reloco::result<void> connect(void *c, const usb_device_handlers &h) noexcept {
      return traits::connect(self(c), h);
    }
    static void disconnect(void *c) noexcept { traits::disconnect(self(c)); }
    static void set_address(void *c, std::uint8_t a) noexcept { traits::set_address(self(c), a); }
    static reloco::result<void> open(void *c, const usb_pipe &p) noexcept { return traits::open(self(c), p); }
    static void close(void *c, const usb_pipe &p) noexcept { traits::close(self(c), p); }
    static void set_halt(void *c, const usb_pipe &p, bool h) noexcept { traits::set_halt(self(c), p, h); }
    static bool halted(void *c, const usb_pipe &p) noexcept { return traits::halted(self(c), p); }
    static reloco::result<void> submit(void *c, usb_transfer &t) noexcept { return traits::submit(self(c), t); }
    static void cancel(void *c, usb_transfer &t) noexcept { traits::cancel(self(c), t); }
  };

  template <typename Backend>
  static constexpr vtable s_vtbl{&entries<Backend>::limits,     &entries<Backend>::connect,
                                 &entries<Backend>::disconnect, &entries<Backend>::set_address,
                                 &entries<Backend>::open,       &entries<Backend>::close,
                                 &entries<Backend>::set_halt,   &entries<Backend>::halted,
                                 &entries<Backend>::submit,     &entries<Backend>::cancel};

  reloco::value_ptr<void> ctx_{};
  reloco::static_ptr<const vtable> vtbl_{};
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
