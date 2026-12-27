// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file usb_host_controller_ref.hpp
 * @brief `structo::hw::usb_host_controller_ref`: a type-erased, non-owning handle over a USB *host*
 * controller (xHCI/EHCI/OHCI, DWC2/DWC3, MUSB ... in host mode), with an interrupt-driven coroutine
 * transfer API. C++20 only (empty otherwise).
 *
 * The controller driver only moves transfers: it accepts a `usb_transfer` (pipe, setup packet,
 * buffer), runs it on the wire, and calls `transfer.complete(status, actual_length)` from its
 * interrupt handler. A coroutine awaiting the transfer is resumed from that call. Everything else
 * (enumeration, descriptors, class drivers) lives above, in `structo/usb/`.
 *
 * Driver contract, via `usb_host_traits<Backend>` (all `noexcept`):
 *
 * @code
 * template <> struct structo::hw::usb_host_traits<my_hcd> {
 *   // Number of root hub ports.
 *   static unsigned port_count(my_hcd &) noexcept;
 *   // Connection/enable/speed of a root port (read the port status register).
 *   static reloco::result<structo::hw::usb_port_status> port_status(my_hcd &, unsigned port) noexcept;
 *   // Resets the port (>= 50 ms, then the 10 ms recovery time) and completes with the port enabled
 *   // and its speed known. A task because the reset takes time: use your timer interrupt to resume it.
 *   static reloco::local_task<void> reset_port(my_hcd &, unsigned port) noexcept;
 *   // Queues `t` on the schedule. Return an error (e.g. error::not_found for a gone device) if it
 *   // cannot be queued. Later, from the IRQ handler (or inline for an immediate completion), call
 *   // t.complete(status, actual). `t` stays valid until complete() or cancel().
 *   static reloco::result<void> submit(my_hcd &, structo::hw::usb_transfer &t) noexcept;
 *   // Withdraws `t` (its awaiting coroutine was destroyed). After this returns the driver must not
 *   // touch `t` or call t.complete() again.
 *   static void cancel(my_hcd &, structo::hw::usb_transfer &t) noexcept;
 *   // Optional: reset the data toggle of an endpoint (after CLEAR_FEATURE(ENDPOINT_HALT) or SET_INTERFACE).
 *   static void reset_data_toggle(my_hcd &, const structo::hw::usb_pipe &) noexcept;
 *   // Optional, both or none; a controller that must know about hubs (xHCI) has them:
 *   static reloco::result<void> configure_hub(my_hcd &, const structo::hw::usb_pipe &,
 *                                             const structo::hw::usb_hub_info &) noexcept;
 *   static void forget_device(my_hcd &, const structo::hw::usb_route &) noexcept;
 * };
 * @endcode
 *
 * The controller keeps data toggles, splits transfers into packets and honours the 2 ms SET_ADDRESS
 * recovery interval itself (or the stack is given a delay callback, see `usb::usb_host`). A transfer
 * ends on a short packet; `actual` is the number of bytes moved.
 */

#include <reloco/coroutine.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/ptr.hpp>
#include <reloco/static_ref.hpp>
#include <reloco/value_ptr.hpp>
#include <structo/detail/erased_context.hpp>

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace structo::hw {

enum class usb_speed : std::uint8_t { low, full, high, super, super_plus };
enum class usb_direction : std::uint8_t { out = 0, in = 1 };
enum class usb_transfer_type : std::uint8_t { control = 0, isochronous = 1, bulk = 2, interrupt = 3 };

/** @brief The 8-byte SETUP stage of a control transfer. */
struct usb_setup_packet {
  std::uint8_t request_type = 0;
  std::uint8_t request = 0;
  std::uint16_t value = 0;
  std::uint16_t index = 0;
  std::uint16_t length = 0;

  [[nodiscard]] constexpr bool device_to_host() const noexcept { return (request_type & 0x80) != 0; }

  /** @brief Little-endian wire format. */
  [[nodiscard]] reloco::array<std::uint8_t, 8> to_bytes() const noexcept {
    return {request_type,
            request,
            static_cast<std::uint8_t>(value),
            static_cast<std::uint8_t>(value >> 8),
            static_cast<std::uint8_t>(index),
            static_cast<std::uint8_t>(index >> 8),
            static_cast<std::uint8_t>(length),
            static_cast<std::uint8_t>(length >> 8)};
  }
};

/** @brief How a device is reached: its root port and the hubs in between. A default route is a root port's device. */
struct usb_route {
  static constexpr unsigned max_depth = 5; ///< Hubs in a row that USB allows.

  std::uint32_t path = 0;      ///< Hub ports from the root on, 1-based, 4 bits each, the first hub's lowest.
  std::uint8_t root_port = 0;  ///< 0-based.
  std::uint8_t tt_address = 0; ///< The high-speed hub that translates for this full/low-speed device; 0 if none does.
  std::uint8_t tt_port = 0;    ///< The port of that hub the device is reached through, 1-based.
  bool tt_multi = false;       ///< That hub has a translator per port, and they are on.

  /** @brief The number of hubs in between. */
  [[nodiscard]] constexpr unsigned depth() const noexcept {
    unsigned n = 0;
    for (std::uint32_t p = path; p != 0; p >>= 4)
      ++n;
    return n;
  }
  /** @brief Whether @p o is this device or behind it. */
  [[nodiscard]] constexpr bool contains(const usb_route &o) const noexcept {
    const std::uint32_t mask = (std::uint32_t{1} << (4 * depth())) - 1;
    return root_port == o.root_port && (o.path & mask) == path;
  }
};

/** @brief What a controller needs to know about a hub before it talks to devices behind it. */
struct usb_hub_info {
  std::uint8_t ports = 0;
  std::uint8_t think_time = 0; ///< Of the transaction translator: 0 to 3 (wHubCharacteristics bits 6:5).
  bool multi_tt = false;       ///< One transaction translator per port, and they are on.
};

/** @brief Where a transfer goes: device address + endpoint + how it behaves. */
struct usb_pipe {
  std::uint8_t address = 0;                     ///< 0 = not yet addressed (default control pipe during enumeration).
  std::uint8_t endpoint = 0;                    ///< Endpoint number 0..15, without the direction bit.
  usb_direction direction = usb_direction::out; ///< Ignored for control pipes (taken from the setup packet).
  usb_transfer_type type = usb_transfer_type::control;
  std::uint16_t max_packet = 8;
  usb_speed speed = usb_speed::full;
  std::uint8_t interval = 0; ///< Interrupt/isochronous polling interval as in the endpoint descriptor.
  usb_route route{};
};

struct usb_port_status {
  bool connected = false;
  bool enabled = false;
  bool changed = false; ///< Connect/disconnect happened since the last read (cleared by the read).
  usb_speed speed = usb_speed::full;
};

enum class usb_status : std::uint8_t {
  ok,
  stall,     ///< Endpoint STALLed (protocol error: control request unsupported, MSC command failed ...).
  timeout,   ///< No response / NAK timeout.
  babble,    ///< Device sent more data than the buffer.
  bus_error, ///< CRC, bit stuffing, PID, DMA ... errors.
  cancelled,
  disconnected, ///< The device went away.
};

/** @brief Outcome of one transfer. */
struct usb_completion {
  usb_status status = usb_status::ok;
  std::size_t actual = 0;

  [[nodiscard]] constexpr bool ok() const noexcept { return status == usb_status::ok; }

  /** @brief `actual` on success, else an `error` (stall/bus errors -> `io_error`, timeout -> `timed_out`, gone ->
   * `operation_canceled`). */
  [[nodiscard]] reloco::result<std::size_t> to_result() const noexcept {
    switch (status) {
    case usb_status::ok:
      return actual;
    case usb_status::timeout:
      return reloco::unexpected(reloco::error::timed_out);
    case usb_status::cancelled:
    case usb_status::disconnected:
      return reloco::unexpected(reloco::error::operation_canceled);
    case usb_status::stall:
    case usb_status::babble:
    case usb_status::bus_error:
    default:
      return reloco::unexpected(reloco::error::io_error);
    }
  }
};

/**
 * @brief One transfer in flight. Lives in the awaiting coroutine's frame; the controller driver reads the
 * request fields and calls `complete()` exactly once.
 */
class RELOCO_POINTER usb_transfer {
public:
  usb_pipe pipe;
  usb_setup_packet setup; ///< Control transfers only.
  /** @brief Source for OUT, destination for IN (or the data stage of a control transfer); its size is the bytes to
   * send or the most to receive. May be empty. The driver writes it only when `is_in()`. */
  reloco::span<std::uint8_t> buffer{};

  usb_transfer() noexcept = default;
  usb_transfer(const usb_transfer &) = delete;
  usb_transfer &operator=(const usb_transfer &) = delete;

  /** @brief True for IN transfers, or control transfers whose setup packet is device-to-host. */
  [[nodiscard]] bool is_in() const noexcept {
    return pipe.type == usb_transfer_type::control ? setup.device_to_host() : pipe.direction == usb_direction::in;
  }

  /** @brief Optional observer, called from `complete()` before the waiter resumes (used by `bootldr::usb_stack`).
   * Borrows its callable, which must outlive the transfer in flight. */
  reloco::optional<reloco::function_ref<void(usb_transfer &)>> done_hook{};

  /** @brief Called by the controller driver (IRQ or inline) to finish the transfer; resumes the waiter. */
  void complete(usb_status status, std::size_t actual) noexcept {
    result_ = usb_completion{status, actual};
    if (done_hook)
      (*done_hook)(*this);
    if (state_.exchange(done, std::memory_order_acq_rel) == waiting)
      waiter_.resume();
  }

protected:
  static constexpr std::uint8_t idle = 0;
  static constexpr std::uint8_t waiting = 1;
  static constexpr std::uint8_t done = 2;

  std::atomic<std::uint8_t> state_{idle};
  std::coroutine_handle<> waiter_{};
  usb_completion result_{};
};

/** @brief Opt-in customization point for a USB host controller; see the file-level docs. */
template <typename Backend> struct usb_host_traits;

namespace detail {

template <typename Backend, typename = void> struct has_usb_host_traits : std::false_type {};
template <typename Backend>
struct has_usb_host_traits<
    Backend,
    std::void_t<decltype(usb_host_traits<Backend>::port_count), decltype(usb_host_traits<Backend>::port_status),
                decltype(usb_host_traits<Backend>::reset_port), decltype(usb_host_traits<Backend>::submit),
                decltype(usb_host_traits<Backend>::cancel)>> : std::true_type {};

template <typename Traits, typename Backend, typename = void> struct usb_has_reset_toggle : std::false_type {};
template <typename Traits, typename Backend>
struct usb_has_reset_toggle<
    Traits, Backend,
    std::void_t<decltype(Traits::reset_data_toggle(std::declval<Backend &>(), std::declval<const usb_pipe &>()))>>
    : std::true_type {};

template <typename Traits, typename Backend, typename = void> struct usb_has_hub_support : std::false_type {};
template <typename Traits, typename Backend>
struct usb_has_hub_support<
    Traits, Backend,
    std::void_t<decltype(Traits::configure_hub(std::declval<Backend &>(), std::declval<const usb_pipe &>(),
                                               std::declval<const usb_hub_info &>())),
                decltype(Traits::forget_device(std::declval<Backend &>(), std::declval<const usb_route &>()))>>
    : std::true_type {};

} // namespace detail

/**
 * @brief Type-erased, non-owning handle over a USB host controller. Unbound refs fail with
 * `error::unsupported_operation`.
 */
class RELOCO_POINTER usb_host_controller_ref {
public:
  struct vtable {
    unsigned (*port_count)(void *ctx) noexcept {};
    reloco::result<usb_port_status> (*port_status)(void *ctx, unsigned port) noexcept {};
    reloco::local_task<void> (*reset_port)(void *ctx, unsigned port) noexcept {};
    reloco::result<void> (*submit)(void *ctx, usb_transfer &t) noexcept {};
    void (*cancel)(void *ctx, usb_transfer &t) noexcept {};
    void (*reset_data_toggle)(void *ctx, const usb_pipe &p) noexcept {};
    reloco::result<void> (*configure_hub)(void *ctx, const usb_pipe &p, const usb_hub_info &hub) noexcept {};
    void (*forget_device)(void *ctx, const usb_route &r) noexcept {};
  };

  /** @brief Awaitable transfer: `usb_completion c = co_await ref.in(pipe, buf);`. */
  class [[nodiscard]] RELOCO_POINTER transfer_awaiter : public usb_transfer {
  public:
    transfer_awaiter(const usb_host_controller_ref &ref RELOCO_LIFETIMEBOUND, const usb_pipe &p,
                     const usb_setup_packet &s, reloco::span<std::uint8_t> buf RELOCO_LIFETIMEBOUND) noexcept
        : ref_(ref) {
      pipe = p;
      setup = s;
      buffer = buf;
    }
    transfer_awaiter(const transfer_awaiter &) = delete;
    transfer_awaiter &operator=(const transfer_awaiter &) = delete;
    transfer_awaiter(transfer_awaiter &&) = delete;
    transfer_awaiter &operator=(transfer_awaiter &&) = delete;
    ~transfer_awaiter() {
      if (submitted_ && state_.load(std::memory_order_acquire) != done)
        ref_.cancel(*this);
    }

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> h RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
      waiter_ = h;
      auto r = ref_.submit(*this);
      if (!r) {
        result_ =
            usb_completion{r.error() == reloco::error::not_found ? usb_status::disconnected : usb_status::bus_error, 0};
        return false;
      }
      submitted_ = true;
      // Completion may already have happened (inline completion, or an IRQ on another CPU).
      return state_.exchange(waiting, std::memory_order_acq_rel) != done;
    }
    usb_completion await_resume() noexcept {
      submitted_ = false;
      return result_;
    }

  private:
    const usb_host_controller_ref &ref_;
    bool submitted_ = false;
  };

  constexpr usb_host_controller_ref() noexcept = default;

  template <typename Backend, std::enable_if_t<detail::has_usb_host_traits<Backend>::value, int> = 0>
  constexpr explicit usb_host_controller_ref(Backend &b RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ctx_(erase(b)), vtbl_(reloco::static_ptr<const vtable>::template of<s_vtbl<Backend>>()) {}

  template <typename Backend, std::enable_if_t<!std::is_lvalue_reference_v<Backend>, int> = 0>
  usb_host_controller_ref(Backend &&) = delete;

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return static_cast<bool>(vtbl_); }

  [[nodiscard]] unsigned port_count() const noexcept {
    return static_cast<bool>(vtbl_) ? vtbl_->port_count(ctx_.get()) : 0;
  }

  [[nodiscard]] reloco::result<usb_port_status> port_status(unsigned port) const noexcept {
    if (!vtbl_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return vtbl_->port_status(ctx_.get(), port);
  }

  /** @brief Resets a root port; completes once it is enabled and `port_status()` reports its speed. */
  RELOCO_CORO_WRAPPER [[nodiscard]] reloco::local_task<void> reset_port(unsigned port) const noexcept {
    if (!vtbl_)
      return fail_void();
    return vtbl_->reset_port(ctx_.get(), port);
  }

  /** @brief Control transfer; the data stage direction comes from `setup`, `data` is its buffer (may be empty). */
  [[nodiscard]] transfer_awaiter
  control(const usb_pipe &pipe, const usb_setup_packet &setup,
          reloco::span<std::uint8_t> data RELOCO_LIFETIMEBOUND = {}) const noexcept RELOCO_LIFETIMEBOUND {
    usb_pipe p = pipe;
    p.type = usb_transfer_type::control;
    p.endpoint = 0;
    return transfer_awaiter{*this, p, setup, data};
  }

  /** @brief Bulk/interrupt IN transfer into `buf`; ends on a short packet or when `buf` is full. */
  [[nodiscard]] transfer_awaiter
  in(const usb_pipe &pipe, reloco::span<std::uint8_t> buf RELOCO_LIFETIMEBOUND) const noexcept RELOCO_LIFETIMEBOUND {
    usb_pipe p = pipe;
    p.direction = usb_direction::in;
    return transfer_awaiter{*this, p, usb_setup_packet{}, buf};
  }

  /** @brief Bulk/interrupt OUT transfer of `buf` (may be empty: a zero-length packet). */
  [[nodiscard]] transfer_awaiter
  out(const usb_pipe &pipe,
      reloco::span<const std::uint8_t> buf RELOCO_LIFETIMEBOUND) const noexcept RELOCO_LIFETIMEBOUND {
    usb_pipe p = pipe;
    p.direction = usb_direction::out;
    return transfer_awaiter{*this, p, usb_setup_packet{}, writable_view(buf)};
  }

  /** @brief Resets an endpoint's data toggle (no-op if the controller does not need it). */
  void reset_data_toggle(const usb_pipe &pipe) const noexcept {
    if (static_cast<bool>(vtbl_))
      vtbl_->reset_data_toggle(ctx_.get(), pipe);
  }

  /** @brief Tells the controller that the device @p control_pipe leads to is a hub, before anything behind it is
   * used. */
  [[nodiscard]] reloco::result<void> configure_hub(const usb_pipe &control_pipe,
                                                   const usb_hub_info &hub) const noexcept {
    if (!vtbl_)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return vtbl_->configure_hub(ctx_.get(), control_pipe, hub);
  }
  /** @brief Tells the controller that the device at @p route, and all behind it, is gone or about to be reset. */
  void forget_device(const usb_route &route) const noexcept {
    if (static_cast<bool>(vtbl_))
      vtbl_->forget_device(ctx_.get(), route);
  }

  /** @brief Raw submit/cancel for code that wraps a controller (e.g. `bootldr::usb_stack`); awaiters use these too. */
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
  // An OUT transfer's source in the transfer's one buffer field: drivers write that buffer only for an IN transfer.
  [[nodiscard]] static reloco::span<std::uint8_t>
  writable_view(reloco::span<const std::uint8_t> buf RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("only out() passes a buffer here, for a transfer whose is_in() is false: a driver writes a "
                  "transfer's buffer only when is_in(), so nothing writes through this view") {
      return reloco::span<std::uint8_t>(const_cast<std::uint8_t *>(buf.data()), buf.size());
    }
  }
  static reloco::local_task<void> fail_void() noexcept {
    co_await reloco::unexpected(reloco::error::unsupported_operation);
  }

  // The backend's address, as the context its entries receive. A const Backend (one shared, with &self operations)
  // is reached again only as const: its entries call erased_as<const Backend>.
  // Making the pointer is safe, as in Rust; only Backend's own entries receive it, and they view it as a Backend &,
  // const when Backend is.
  template <typename Backend> static void *erase(Backend &b RELOCO_LIFETIMEBOUND) noexcept {
    return reloco::ptr::cast<void>(reloco::ptr::cast_mut(reloco::ptr::from_ref(b)));
  }

  template <typename Backend> static unsigned port_count_entry(void *c) noexcept {
    return usb_host_traits<Backend>::port_count(::structo::detail::erased_as<Backend>(c));
  }
  template <typename Backend> static reloco::result<usb_port_status> port_status_entry(void *c, unsigned p) noexcept {
    return usb_host_traits<Backend>::port_status(::structo::detail::erased_as<Backend>(c), p);
  }
  template <typename Backend>
  RELOCO_CORO_WRAPPER static reloco::local_task<void> reset_port_entry(void *c RELOCO_LIFETIMEBOUND,
                                                                       unsigned p) noexcept {
    return usb_host_traits<Backend>::reset_port(::structo::detail::erased_as<Backend>(c), p);
  }
  template <typename Backend> static reloco::result<void> submit_entry(void *c, usb_transfer &t) noexcept {
    return usb_host_traits<Backend>::submit(::structo::detail::erased_as<Backend>(c), t);
  }
  template <typename Backend> static void cancel_entry(void *c, usb_transfer &t) noexcept {
    usb_host_traits<Backend>::cancel(::structo::detail::erased_as<Backend>(c), t);
  }
  template <typename Backend> static void reset_toggle_entry(void *c, const usb_pipe &p) noexcept {
    using traits = usb_host_traits<Backend>;
    if constexpr (detail::usb_has_reset_toggle<traits, Backend>::value)
      traits::reset_data_toggle(::structo::detail::erased_as<Backend>(c), p);
    else {
      (void)c;
      (void)p;
    }
  }

  template <typename Backend>
  static reloco::result<void> configure_hub_entry(void *c, const usb_pipe &p, const usb_hub_info &hub) noexcept {
    using traits = usb_host_traits<Backend>;
    if constexpr (detail::usb_has_hub_support<traits, Backend>::value) {
      return traits::configure_hub(::structo::detail::erased_as<Backend>(c), p, hub);
    } else {
      (void)c;
      (void)p;
      (void)hub;
      return {};
    }
  }
  template <typename Backend> static void forget_device_entry(void *c, const usb_route &r) noexcept {
    using traits = usb_host_traits<Backend>;
    if constexpr (detail::usb_has_hub_support<traits, Backend>::value) {
      traits::forget_device(::structo::detail::erased_as<Backend>(c), r);
    } else {
      (void)c;
      (void)r;
    }
  }

  template <typename Backend>
  static constexpr vtable s_vtbl{&port_count_entry<Backend>,    &port_status_entry<Backend>,
                                 &reset_port_entry<Backend>,    &submit_entry<Backend>,
                                 &cancel_entry<Backend>,        &reset_toggle_entry<Backend>,
                                 &configure_hub_entry<Backend>, &forget_device_entry<Backend>};

  reloco::value_ptr<void> ctx_{};
  reloco::static_ptr<const vtable> vtbl_{};
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
