// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file net_device_ref.hpp
 * @brief `structo::hw::net_device_ref`: a type-erased, non-owning,
 * *coroutine-based* handle over a frame-oriented network device (SLIP, PPP,
 * Ethernet ...), plus the `net_device_traits<Backend>` customization point.
 * C++20 only (empty otherwise; `RELOCO_HAS_COROUTINES` is 0).
 *
 * `send`/`receive` return `reloco::local_task`s. How a backend completes them is
 * its own business, which is what lets the same consumer code run over a
 * polled device (see `polled_net_device.hpp`) or, later, an interrupt-driven
 * one whose ISR/bottom half resumes the parked coroutine. Same shape as
 * `uart_ref`: a context pointer plus a `const vtable *`, no RTTI.
 *
 * ## Customizing: `net_device_traits<Backend>`
 *
 * @code
 * template <> struct structo::hw::net_device_traits<my_backend> {
 *   // Largest frame (as seen by the stack) the device can carry.
 *   static std::size_t mtu(const my_backend &) noexcept;
 *   // Whether the link is usable now (carrier / PPP LCP opened ...).
 *   static reloco::result<bool> link_up(my_backend &) noexcept;
 *   // Completes with one received frame copied into `dst` (its length);
 *   // `dst` stays valid until the task finishes.
 *   static reloco::local_task<std::size_t> receive(my_backend &, reloco::span<std::uint8_t> dst) noexcept;
 *   // Completes once the whole frame has been queued for transmission.
 *   static reloco::local_task<void> send(my_backend &, reloco::span<const std::uint8_t> frame) noexcept;
 * };
 * @endcode
 *
 * Optionally (SLIP/PPP have none) a link-layer address:
 *
 * @code
 * static reloco::result<structo::hw::net_mac_address> mac_address(my_backend &) noexcept;
 * @endcode
 *
 * If absent, `net_device_ref::mac_address()` fails with
 * `error::unsupported_operation`.
 *
 * Optional services a stack reaches through the same handle (the device is lent once, so the stack never needs a
 * second reference to it):
 * @code
 * static void poll(my_backend &) noexcept;                                    // run every reactor round
 * static void configure_ipv4(my_backend &, const structo::net::ipv4_config &) noexcept; // address in use
 * static reloco::local_task<void> service(my_backend &) noexcept;             // periodic upkeep (ARP)
 * static structo::net::ppp_link *ppp_link(my_backend &) noexcept;             // a PPP link's negotiated address
 * @endcode
 * Absent ones do nothing (`ppp_link()` is empty). Unbound refs fail the same way (their
 * tasks complete immediately with it).
 */

#include <reloco/coroutine.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/static_ref.hpp>
#include <reloco/value_ptr.hpp>
#include <structo/detail/erased_context.hpp>

#if RELOCO_HAS_COROUTINES

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <reloco/array.hpp>
#include <type_traits>
#include <utility>

namespace structo {

using namespace reloco;

namespace net {
struct ipv4_config;
class ppp_link;
class ipv6_port;
} // namespace net

namespace hw {

/** @brief 48-bit link-layer (Ethernet) address. */
using net_mac_address = reloco::array<std::uint8_t, 6>;

/** @brief Customization point; left undefined for backends that haven't opted in. */
template <typename Backend> struct net_device_traits;

namespace detail {

template <typename Backend, typename = void> struct has_net_device_traits : std::false_type {};

template <typename Backend>
struct has_net_device_traits<
    Backend, std::void_t<decltype(net_device_traits<Backend>::mtu), decltype(net_device_traits<Backend>::link_up),
                         decltype(net_device_traits<Backend>::send), decltype(net_device_traits<Backend>::receive)>>
    : std::true_type {};

// Detects the optional Traits::mac_address.
template <typename Traits, typename Backend, typename = void> struct net_has_mac_address : std::false_type {};
template <typename Traits, typename Backend>
struct net_has_mac_address<Traits, Backend, std::void_t<decltype(Traits::mac_address(std::declval<Backend &>()))>>
    : std::true_type {};

// The optional services: Traits::poll, configure_ipv4, service, ppp_link and ipv6.
template <typename Traits, typename Backend, typename = void> struct net_has_poll : std::false_type {};
template <typename Traits, typename Backend>
struct net_has_poll<Traits, Backend, std::void_t<decltype(Traits::poll(std::declval<Backend &>()))>> : std::true_type {
};
template <typename Traits, typename Backend, typename = void> struct net_has_configure_ipv4 : std::false_type {};
template <typename Traits, typename Backend>
struct net_has_configure_ipv4<
    Traits, Backend,
    std::void_t<decltype(Traits::configure_ipv4(std::declval<Backend &>(), std::declval<const net::ipv4_config &>()))>>
    : std::true_type {};
template <typename Traits, typename Backend, typename = void> struct net_has_service : std::false_type {};
template <typename Traits, typename Backend>
struct net_has_service<Traits, Backend, std::void_t<decltype(Traits::service(std::declval<Backend &>()))>>
    : std::true_type {};
template <typename Traits, typename Backend, typename = void> struct net_has_ppp_link : std::false_type {};
template <typename Traits, typename Backend>
struct net_has_ppp_link<Traits, Backend, std::void_t<decltype(Traits::ppp_link(std::declval<Backend &>()))>>
    : std::true_type {};
template <typename Traits, typename Backend, typename = void> struct net_has_ipv6 : std::false_type {};
template <typename Traits, typename Backend>
struct net_has_ipv6<Traits, Backend, std::void_t<decltype(Traits::ipv6(std::declval<Backend &>()))>> : std::true_type {
};

} // namespace detail

/**
 * @brief Type-erased, non-owning handle over a polled network device.
 * Unbound refs fail every operation with `error::unsupported_operation`.
 */
class RELOCO_POINTER net_device_ref {
public:
  /** @brief Fixed, per-bound-backend-type dispatch table. */
  struct vtable {
    std::size_t (*mtu)(const void *ctx) noexcept {};
    result<bool> (*link_up)(void *ctx) noexcept {};
    result<net_mac_address> (*mac_address)(void *ctx) noexcept {};
    local_task<void> (*send)(void *ctx, span<const std::uint8_t> frame) noexcept {};
    local_task<std::size_t> (*receive)(void *ctx, span<std::uint8_t> dst) noexcept {};
    // Optional services; null when the backend has none.
    void (*poll)(void *ctx) noexcept {};
    void (*configure_ipv4)(void *ctx, const net::ipv4_config &cfg) noexcept {};
    local_task<void> (*service)(void *ctx) noexcept {};
    net::ppp_link *(*ppp_link)(void *ctx) noexcept {};
    const net::ipv6_port *(*ipv6)(void *ctx) noexcept {};
  };

  constexpr net_device_ref() noexcept = default;

  /** @brief Binds to `b`, which must outlive this handle and its copies. */
  template <typename Backend, std::enable_if_t<detail::has_net_device_traits<Backend>::value, int> = 0>
  constexpr explicit net_device_ref(Backend &b RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ctx_(std::addressof(b)), vtbl_(reloco::static_ptr<const vtable>::template of<s_vtbl<Backend>>()) {}

  /** @brief Rejects rvalue/temporary backend bindings. */
  template <typename Backend, std::enable_if_t<!std::is_lvalue_reference_v<Backend>, int> = 0>
  net_device_ref(Backend &&) = delete;

  [[nodiscard]] constexpr explicit operator bool() const noexcept { return static_cast<bool>(vtbl_); }

  /** @brief Maximum frame size; `0` for an unbound ref. */
  [[nodiscard]] std::size_t mtu() const noexcept { return static_cast<bool>(vtbl_) ? vtbl_->mtu(ctx_.get()) : 0; }

  [[nodiscard]] result<bool> link_up() const noexcept {
    if (!vtbl_)
      return reloco::unexpected(error::unsupported_operation);
    return vtbl_->link_up(ctx_.get());
  }

  [[nodiscard]] result<net_mac_address> mac_address() const noexcept {
    if (!vtbl_)
      return reloco::unexpected(error::unsupported_operation);
    return vtbl_->mac_address(ctx_.get());
  }

  /** @brief Task completing once `frame` is queued (must stay valid until then). */
  RELOCO_CORO_WRAPPER [[nodiscard]] local_task<void>
  send(span<const std::uint8_t> frame RELOCO_LIFETIMEBOUND) const noexcept {
    if (!vtbl_)
      return fail_void();
    return vtbl_->send(ctx_.get(), frame);
  }

  /** @brief Task completing with the length of one frame received into `dst` (must stay valid until then). */
  RELOCO_CORO_WRAPPER [[nodiscard]] local_task<std::size_t>
  receive(span<std::uint8_t> dst RELOCO_LIFETIMEBOUND) const noexcept {
    if (!vtbl_)
      return fail_size();
    return vtbl_->receive(ctx_.get(), dst);
  }

  /** @brief The device needs polling every reactor round (`poll()` does something). */
  [[nodiscard]] bool pollable() const noexcept { return static_cast<bool>(vtbl_) && vtbl_->poll != nullptr; }
  /** @brief Runs one round of a polled device's work; nothing for other devices. */
  void poll() const noexcept {
    if (pollable())
      vtbl_->poll(ctx_.get());
  }
  /** @brief The device has periodic upkeep (`configure_ipv4()`/`service()` do something), as an Ethernet layer. */
  [[nodiscard]] bool serviced() const noexcept { return static_cast<bool>(vtbl_) && vtbl_->service != nullptr; }
  /** @brief Tells the device the IPv4 configuration in use (an Ethernet layer answers ARP for it). */
  void configure_ipv4(const net::ipv4_config &cfg) const noexcept {
    if (static_cast<bool>(vtbl_) && vtbl_->configure_ipv4 != nullptr)
      vtbl_->configure_ipv4(ctx_.get(), cfg);
  }
  /** @brief Periodic upkeep (ARP replies, retries); completes at once for devices without any. */
  RELOCO_CORO_WRAPPER [[nodiscard]] local_task<void> service() const noexcept {
    if (!serviced())
      return done();
    return vtbl_->service(ctx_.get());
  }
  /** @brief The PPP link under the device, whose negotiated address the stack uses; empty for other devices. */
  [[nodiscard]] reloco::optional<net::ppp_link &> ppp_link() const noexcept RELOCO_LIFETIMEBOUND {
    if (!vtbl_ || vtbl_->ppp_link == nullptr)
      return reloco::nullopt;
    net::ppp_link *l = vtbl_->ppp_link(ctx_.get());
    if (l == nullptr)
      return reloco::nullopt;
    RELOCO_UNSAFE("the backend's ppp_link hook returns its own link, which lives as long as the bound backend") {
      return reloco::optional<net::ppp_link &>(*l);
    }
  }
  /** @brief What the device knows of IPv6 on its link: addresses, routers and neighbours; empty if it does not speak
   * it. */
  [[nodiscard]] reloco::optional<const net::ipv6_port &> ipv6() const noexcept RELOCO_LIFETIMEBOUND {
    if (!vtbl_ || vtbl_->ipv6 == nullptr)
      return reloco::nullopt;
    const net::ipv6_port *i = vtbl_->ipv6(ctx_.get());
    if (i == nullptr)
      return reloco::nullopt;
    RELOCO_UNSAFE("the backend's ipv6 hook returns the interface it borrows, which outlives the bound backend") {
      return reloco::optional<const net::ipv6_port &>(*i);
    }
  }

private:
  template <typename Backend> static void poll_entry(void *ctx) noexcept {
    net_device_traits<Backend>::poll(::structo::detail::erased_as<Backend>(ctx));
  }
  template <typename Backend> static void configure_ipv4_entry(void *ctx, const net::ipv4_config &cfg) noexcept {
    net_device_traits<Backend>::configure_ipv4(::structo::detail::erased_as<Backend>(ctx), cfg);
  }
  template <typename Backend>
  RELOCO_CORO_WRAPPER static local_task<void> service_entry(void *ctx RELOCO_LIFETIMEBOUND) noexcept {
    return net_device_traits<Backend>::service(::structo::detail::erased_as<Backend>(ctx));
  }
  template <typename Backend> static net::ppp_link *ppp_link_entry(void *ctx) noexcept {
    return net_device_traits<Backend>::ppp_link(::structo::detail::erased_as<Backend>(ctx));
  }
  template <typename Backend> static const net::ipv6_port *ipv6_entry(void *ctx) noexcept {
    return net_device_traits<Backend>::ipv6(::structo::detail::erased_as<Backend>(ctx));
  }
  // The optional entries, null where the backend has no such service.
  using poll_fn = void (*)(void *) noexcept;
  using configure_fn = void (*)(void *, const net::ipv4_config &) noexcept;
  using service_fn = local_task<void> (*)(void *) noexcept;
  using ppp_link_fn = net::ppp_link *(*)(void *) noexcept;
  using ipv6_fn = const net::ipv6_port *(*)(void *) noexcept;
  template <typename Backend> static constexpr poll_fn poll_ptr() noexcept {
    if constexpr (detail::net_has_poll<net_device_traits<Backend>, Backend>::value)
      return &poll_entry<Backend>;
    else
      return nullptr;
  }
  template <typename Backend> static constexpr configure_fn configure_ptr() noexcept {
    if constexpr (detail::net_has_configure_ipv4<net_device_traits<Backend>, Backend>::value)
      return &configure_ipv4_entry<Backend>;
    else
      return nullptr;
  }
  template <typename Backend> static constexpr service_fn service_ptr() noexcept {
    if constexpr (detail::net_has_service<net_device_traits<Backend>, Backend>::value)
      return &service_entry<Backend>;
    else
      return nullptr;
  }
  template <typename Backend> static constexpr ppp_link_fn ppp_link_ptr() noexcept {
    if constexpr (detail::net_has_ppp_link<net_device_traits<Backend>, Backend>::value)
      return &ppp_link_entry<Backend>;
    else
      return nullptr;
  }
  template <typename Backend> static constexpr ipv6_fn ipv6_ptr() noexcept {
    if constexpr (detail::net_has_ipv6<net_device_traits<Backend>, Backend>::value)
      return &ipv6_entry<Backend>;
    else
      return nullptr;
  }

  template <typename Backend> static std::size_t mtu_entry(const void *ctx) noexcept {
    return net_device_traits<Backend>::mtu(::structo::detail::erased_as<const Backend>(ctx));
  }
  template <typename Backend> static result<bool> link_up_entry(void *ctx) noexcept {
    return net_device_traits<Backend>::link_up(::structo::detail::erased_as<Backend>(ctx));
  }
  template <typename Backend> static result<net_mac_address> mac_address_entry(void *ctx) noexcept {
    using traits = net_device_traits<Backend>;
    if constexpr (detail::net_has_mac_address<traits, Backend>::value) {
      return traits::mac_address(::structo::detail::erased_as<Backend>(ctx));
    } else {
      (void)ctx;
      return reloco::unexpected(error::unsupported_operation);
    }
  }
  template <typename Backend>
  RELOCO_CORO_WRAPPER static local_task<void> send_entry(void *ctx RELOCO_LIFETIMEBOUND,
                                                         span<const std::uint8_t> frame RELOCO_LIFETIMEBOUND) noexcept {
    return net_device_traits<Backend>::send(::structo::detail::erased_as<Backend>(ctx), frame);
  }
  template <typename Backend>
  RELOCO_CORO_WRAPPER static local_task<std::size_t>
  receive_entry(void *ctx RELOCO_LIFETIMEBOUND, span<std::uint8_t> dst RELOCO_LIFETIMEBOUND) noexcept {
    return net_device_traits<Backend>::receive(::structo::detail::erased_as<Backend>(ctx), dst);
  }

  static local_task<void> fail_void() noexcept {
    // local_task<void> cannot `co_return` an error; awaiting an unexpected ends it with one.
    co_await reloco::unexpected(error::unsupported_operation);
  }
  static local_task<std::size_t> fail_size() noexcept { co_return reloco::unexpected(error::unsupported_operation); }
  static local_task<void> done() noexcept { co_return; }

  template <typename Backend>
  static constexpr vtable s_vtbl{&mtu_entry<Backend>,      &link_up_entry<Backend>, &mac_address_entry<Backend>,
                                 &send_entry<Backend>,     &receive_entry<Backend>, poll_ptr<Backend>(),
                                 configure_ptr<Backend>(), service_ptr<Backend>(),  ppp_link_ptr<Backend>(),
                                 ipv6_ptr<Backend>()};

  reloco::value_ptr<void> ctx_{};
  reloco::static_ptr<const vtable> vtbl_{};
};

} // namespace hw
} // namespace structo

#endif // RELOCO_HAS_COROUTINES
