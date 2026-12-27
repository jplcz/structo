// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file usb_stack.hpp
 * @brief `structo::bootldr::usb_stack`: USB host hot-plug management running on the boot loader's reactor, in the
 * spirit of `netstack`. C++20 only. It watches the root ports and those of every hub, enumerates what is plugged in,
 * finds a registered *driver* for it by calling its `match` callback, and **spawns the driver's coroutine** to manage
 * the device. The stack owns the coroutines it spawned: destroying the stack ends those still running. When the device
 * is unplugged the coroutine is not killed: all its transfers fail with `error::operation_canceled`,
 * `usb_attached_device::gone()` turns true and `gone_event()` is set, so the coroutine can clean up by itself and
 * return.
 *
 * Memory comes from a heap allocator (`reloco::allocator_ref`, default: `reloco::default_allocator()`): every attached
 * device is a `reloco::shared_ptr<usb_attached_device>`. The stack holds one reference while the device is plugged in
 * and each driver coroutine gets its own, so the device object (descriptors, pipes) stays valid until the coroutine
 * ends, even after the unplug.
 *
 * The controller driver must complete transfers from the reactor's thread (e.g. from the poller `poll_with()`
 * starts), because a completion resumes the waiting coroutine inline.
 * The controller handle passed in must outlive the stack and every device handle.
 *
 * @code
 * // A driver: `match` looks at the descriptors, `attach` returns the coroutine that manages the device.
 * bool match_serial(const my_app &, const structo::usb::usb_device &d) noexcept {
 *   return d.config().find_interface(structo::usb::usb_class::cdc, structo::usb::cdc::subclass_acm).has_value();
 * }
 * reloco::local_task<void> serial_task(const my_app &, const structo::bootldr::usb_stack &stack,
 *                                structo::bootldr::usb_device_ptr dev) noexcept {  // the ptr keeps `dev` alive
 *   structo::usb::cdc_acm<256, 256> serial;
 *   if (!co_await serial.attach(dev->device()))              // any transfer error: give up
 *     co_return;
 *   auto parts = serial.split();                              // the two pumps and the port
 *   structo::bootldr::task_handle<> rx(stack.io()), tx(stack.io());
 *   (void)rx.spawn(parts.rx.run());                           // pumps end by themselves
 *   (void)tx.spawn(parts.tx.run());                           // when transfers fail
 *   // ... use structo::hw::uart_ref{parts.port} while the device is present ...
 *   (void)co_await reloco::io::wait_event(stack.io(), dev->gone_event()); // set when the device is unplugged
 *   parts.port.detach();                                      // wake the pumps...
 *   (void)co_await rx.join();                                 // ...and wait for them before `serial` dies
 *   (void)co_await tx.join();
 * }
 *
 * structo::bootldr::usb_stack usb{r, hcd_ref};                // hcd_ref: hw::usb_host_controller_ref
 * usb.add_driver({&match_serial, &serial_task});              // register as many drivers as you like
 * usb.poll_with([&my_hcd]() noexcept { service_hcd(my_hcd); }); // service the controller every round
 * usb.start();                                                // spawn one watcher task per root port
 * (void)r.run();
 * @endcode
 */

#include "reactor.hpp"

#include "../hw/usb_hcd_env.hpp"
#include "../usb/hub.hpp"
#include "../usb/usb_host.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/allocator.hpp>
#include <reloco/cell.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/ptr.hpp>
#include <reloco/shared_ptr.hpp>
#include <reloco/unique_ptr.hpp>
#include <reloco/value_ptr.hpp>
#include <reloco/vector.hpp>

#include <new>
#include <type_traits>
#include <utility>

namespace structo::bootldr {

/**
 * @brief Per-device pass-through controller: remembers the transfers in flight so that, on unplug, they can be
 * completed with `disconnected` even if the controller driver does not do it, and rejects new ones.
 */
class usb_device_gate {
public:
  usb_device_gate(hw::usb_host_controller_ref real RELOCO_LIFETIMEBOUND,
                  reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept
      : real_(real), pending_(std::in_place, alloc) {}
  usb_device_gate(const usb_device_gate &) = delete;
  usb_device_gate &operator=(const usb_device_gate &) = delete;

  [[nodiscard]] unsigned port_count() const noexcept { return real_.port_count(); }
  [[nodiscard]] reloco::result<hw::usb_port_status> port_status(unsigned port) const noexcept {
    return real_.port_status(port);
  }
  RELOCO_CORO_WRAPPER [[nodiscard]] reloco::local_task<void> reset_port(unsigned port) const noexcept {
    return real_.reset_port(port);
  }
  void reset_data_toggle(const hw::usb_pipe &p) const noexcept { real_.reset_data_toggle(p); }
  [[nodiscard]] reloco::result<void> configure_hub(const hw::usb_pipe &p, const hw::usb_hub_info &hub) const noexcept {
    return gone_.get() ? reloco::unexpected(reloco::error::not_found) : real_.configure_hub(p, hub);
  }
  void forget_device(const hw::usb_route &r) const noexcept { real_.forget_device(r); }

  // t keeps a hook back to the gate (done_hook) while it is in flight.
  reloco::result<void> submit(hw::usb_transfer &t) const noexcept RELOCO_LIFETIME_CAPTURE_BY(t) {
    if (gone_.get())
      return reloco::unexpected(reloco::error::not_found);
    // Room first, then the hook: once registered, the gate holds t (Rust's `&mut`) and t is reached only through
    // its registration.
    hw::registered_transfer reg;
    {
      const auto pending = pending_.borrow_mut();
      if (const auto r = pending->try_reserve(pending->size() + 1); !r)
        return r;
      t.done_hook = reloco::function_ref<void(hw::usb_transfer &)>(reloco::nontype<&usb_device_gate::on_done>, *this);
      reg.bind(t);
      const auto pushed = pending->try_push_back(reg);
      RELOCO_ASSERT(pushed.has_value(), "usb_device_gate: room was reserved above");
      (void)pushed;
    }
    // No borrow is held: a controller that completes the transfer at once reaches on_done, which takes one.
    const auto r = real_.submit(reg.transfer());
    if (!r) {
      // Not submitted, so nothing completed it: its registration is still pending.
      reg.transfer().done_hook = reloco::nullopt;
      forget(reg.transfer());
    }
    return r;
  }

  void cancel(hw::usb_transfer &t) const noexcept {
    forget(t);
    real_.cancel(t);
  }

  /** @brief Marks the device gone and fails every transfer in flight (their coroutines resume with an error). */
  void disconnect() const noexcept {
    gone_.set(true);
    for (;;) {
      hw::registered_transfer reg;
      {
        const auto pending = pending_.borrow_mut();
        if (pending->size() == 0)
          return;
        reg = (*pending)[pending->size() - 1];
        (void)pending->try_pop_back();
      }
      // Unregistered above, outside any borrow: complete() resumes the transfer's coroutine, which may submit again.
      hw::usb_transfer &t = reg.transfer();
      real_.cancel(t);
      t.complete(hw::usb_status::disconnected, 0);
    }
  }

  [[nodiscard]] bool gone() const noexcept { return gone_.get(); }

private:
  void on_done(hw::usb_transfer &t) const noexcept { forget(t); }

  void forget(const hw::usb_transfer &t) const noexcept {
    const auto pending = pending_.borrow_mut();
    for (std::size_t i = 0; i < pending->size(); ++i)
      if ((*pending)[i].holds(t)) {
        (void)pending->try_erase_at(i);
        return;
      }
  }

  hw::usb_host_controller_ref real_;
  // Transfers in flight through the real controller; borrowed only within one call, never across a completion.
  reloco::ref_cell<reloco::vector<hw::registered_transfer>> pending_;
  reloco::cell<bool> gone_{false};
};

} // namespace structo::bootldr

// The gate is shared (its operations take &self), so a controller ref may borrow it shared.
template <> struct structo::hw::usb_host_traits<const structo::bootldr::usb_device_gate> {
  using gate = structo::bootldr::usb_device_gate;
  static unsigned port_count(const gate &g) noexcept { return g.port_count(); }
  static reloco::result<usb_port_status> port_status(const gate &g, unsigned p) noexcept { return g.port_status(p); }
  RELOCO_CORO_WRAPPER static reloco::local_task<void> reset_port(const gate &g, unsigned p) noexcept {
    return g.reset_port(p);
  }
  static reloco::result<void> submit(const gate &g, usb_transfer &t) noexcept { return g.submit(t); }
  static void cancel(const gate &g, usb_transfer &t) noexcept { g.cancel(t); }
  static void reset_data_toggle(const gate &g, const usb_pipe &p) noexcept { g.reset_data_toggle(p); }
  static reloco::result<void> configure_hub(const gate &g, const usb_pipe &p, const usb_hub_info &hub) noexcept {
    return g.configure_hub(p, hub);
  }
  static void forget_device(const gate &g, const usb_route &r) noexcept { g.forget_device(r); }
};
template <>
struct structo::hw::usb_host_traits<structo::bootldr::usb_device_gate>
    : structo::hw::usb_host_traits<const structo::bootldr::usb_device_gate> {};

namespace structo::bootldr {

class usb_stack;

/** @brief A device the stack enumerated. Shared between the stack and the coroutine(s) managing it. */
class RELOCO_OWNER usb_attached_device {
public:
  usb_attached_device(const reactor &r RELOCO_LIFETIMEBOUND, hw::usb_host_controller_ref real RELOCO_LIFETIMEBOUND,
                      reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND, unsigned port) noexcept
      : gate_(real, alloc), cfg_(alloc), dev_(hw::usb_host_controller_ref{std::as_const(gate_)}, {}), gone_event_(r),
        port_(port) {}
  usb_attached_device(const usb_attached_device &) = delete;
  usb_attached_device &operator=(const usb_attached_device &) = delete;

  /** @brief The enumerated device: descriptors, `control()`, pipes, string reads. Transfers fail once it is gone. */
  [[nodiscard]] const usb::usb_device &device() const & noexcept RELOCO_LIFETIMEBOUND { return dev_; }
  [[nodiscard]] const usb::usb_device &device() const && = delete;
  /** @brief The root port the device is on, or behind: `device().route()` tells more. */
  [[nodiscard]] unsigned port() const noexcept { return port_; }
  /** @brief True after the device was unplugged. */
  [[nodiscard]] bool gone() const noexcept { return gate_.gone(); }
  /** @brief Set when the device is unplugged: `co_await reloco::io::wait_event(r, dev->gone_event())`. */
  [[nodiscard]] const reactor::event &gone_event() const & noexcept RELOCO_LIFETIMEBOUND { return gone_event_; }

private:
  friend class usb_stack;

  // Before the device is shared: it sizes the configuration storage dev_ reads.
  reloco::result<void> init(std::size_t config_bytes) & noexcept {
    if (const auto r = cfg_.try_resize(config_bytes, std::uint8_t{0}); !r)
      return r;
    dev_.set_config_storage(reloco::span<std::uint8_t>(cfg_.data(), cfg_.size()));
    return {};
  }

  usb_device_gate gate_;
  reloco::vector<std::uint8_t> cfg_; // dev_ reads its configuration from here: declared first, destroyed last
  usb::usb_device dev_;
  reactor::event gone_event_;
  unsigned port_{};
};

using usb_device_ptr = reloco::shared_ptr<usb_attached_device>;

/** @brief A device driver: recognises devices and supplies the coroutine that manages one. Built by `bind` from
 * the object whose functions implement it, which the driver borrows. */
class RELOCO_POINTER usb_driver {
public:
  /**
   * @brief A driver of functions that get @p ctx back typed: `Match` is `bool (*)(T &, const usb::usb_device &)
   * noexcept`, `Attach` is `reloco::local_task<void> (*)(T &, const usb_stack &, usb_device_ptr) noexcept` and the
   * optional `Detach` is `void (*)(T &, const usb_attached_device &) noexcept` (`T` may be const). The driver borrows
   * @p ctx.
   */
  template <auto Match, auto Attach, auto Detach = nullptr, typename T>
  [[nodiscard]] static usb_driver bind(T &ctx RELOCO_LIFETIMEBOUND) noexcept {
    usb_driver d;
    d.match_ = &match_as<Match, T>;
    d.attach_ = &attach_as<Attach, T>;
    if constexpr (!std::is_null_pointer_v<decltype(Detach)>)
      d.detached_ = &detach_as<Detach, T>;
    d.ctx_ = reloco::ptr::cast<void>(reloco::ptr::cast_mut(reloco::ptr::from_ref(ctx)));
    return d;
  }

  /** @brief True if this driver handles `dev` (it looks at `dev.descriptor()` / `dev.config()`). */
  [[nodiscard]] bool matches(const usb::usb_device &dev) const noexcept { return match_(ctx_, dev); }
  /** @brief The coroutine managing `dev`, for the stack to spawn; it keeps `dev` (a shared handle) in its frame. */
  [[nodiscard]] RELOCO_CORO_WRAPPER reloco::local_task<void> attach(const usb_stack &stack RELOCO_LIFETIMEBOUND,
                                                                    usb_device_ptr dev) const noexcept {
    return attach_(ctx_, stack, std::move(dev));
  }
  /** @brief Synchronous unplug notice, right after unplug and before the coroutine resumes with errors. */
  void detached(const usb_attached_device &dev) const noexcept {
    if (detached_ != nullptr)
      detached_(ctx_, dev);
  }

private:
  using match_fn = bool (*)(void *ctx, const usb::usb_device &dev) noexcept;
  using attach_fn = reloco::local_task<void> (*)(void *ctx, const usb_stack &stack, usb_device_ptr dev) noexcept;
  using detach_fn = void (*)(void *ctx, const usb_attached_device &dev) noexcept;

  usb_driver() noexcept = default;

  template <auto Match, typename T> static bool match_as(void *ctx, const usb::usb_device &dev) noexcept {
    RELOCO_UNSAFE("only bind registers this function, beside the address of a T the driver borrows") {
      return Match(*static_cast<T *>(ctx), dev);
    }
  }
  template <auto Attach, typename T>
  RELOCO_CORO_WRAPPER static reloco::local_task<void>
  attach_as(void *ctx RELOCO_LIFETIMEBOUND, const usb_stack &stack RELOCO_LIFETIMEBOUND, usb_device_ptr dev) noexcept {
    RELOCO_UNSAFE("only bind registers this function, beside the address of a T the driver borrows") {
      return Attach(*static_cast<T *>(ctx), stack, std::move(dev));
    }
  }
  template <auto Detach, typename T> static void detach_as(void *ctx, const usb_attached_device &dev) noexcept {
    RELOCO_UNSAFE("only bind registers this function, beside the address of a T the driver borrows") {
      Detach(*static_cast<T *>(ctx), dev);
    }
  }

  match_fn match_ = nullptr;
  attach_fn attach_ = nullptr;
  detach_fn detached_ = nullptr;
  void *ctx_ = nullptr;
};

enum class usb_event_kind : std::uint8_t {
  attached,          ///< Enumerated and handed to a driver.
  unclaimed,         ///< Enumerated but no driver matched; the device stays configured until unplugged.
  detached,          ///< Unplugged.
  enumeration_failed ///< Something was plugged in but could not be enumerated (the error is passed along).
};

/** @brief Static configuration of a `usb_stack`. */
struct usb_stack_config {
  std::uint32_t poll_ms = 100;     ///< Port status poll period (also the latency if `notify_port_change` is unused).
  std::uint32_t debounce_ms = 100; ///< Wait after a connect before resetting the port.
  std::size_t max_config_bytes = 1024; ///< Configuration descriptor buffer per device (larger ones fail to enumerate).
};

class RELOCO_OWNER usb_stack {
public:
  /** @brief Observer of plug/unplug events. `port` is the root port, also of a device behind a hub. `dev` is empty for
   * `enumeration_failed`; `status` is the error then. */
  using event_fn =
      reloco::function_ref<void(usb_event_kind kind, unsigned port, reloco::optional<const usb_attached_device &> dev,
                                const reloco::result<void> &status)>;

  usb_stack(const reactor &r RELOCO_LIFETIMEBOUND, hw::usb_host_controller_ref hcd RELOCO_LIFETIMEBOUND,
            const usb_stack_config &cfg = {},
            reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND = reloco::default_allocator()) noexcept
      : io_(&r), hcd_(hcd), cfg_(cfg), alloc_(alloc),
        host_(hcd, reloco::nontype<&usb_stack::sleep_ms>, std::as_const(*this)), drivers_(alloc), ports_(alloc),
        change_(r), tasks_(alloc), driver_tasks_(alloc) {}
  usb_stack(const usb_stack &) = delete;
  usb_stack &operator=(const usb_stack &) = delete;
  ~usb_stack() { stop(); }

  /** @brief The reactor, for driver coroutines that need to spawn or sleep. */
  [[nodiscard]] const reactor &io() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("io_ was bound from the reactor the constructor borrows (RELOCO_LIFETIMEBOUND)") { return *io_; }
  }
  [[nodiscard]] const reactor &io() const && = delete;

  /** @brief Registers a driver (first match wins, in registration order). May be called while running. */
  [[nodiscard]] reloco::result<void> add_driver(usb_driver d RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    return drivers_.try_push_back(d);
  }

  /** @brief Installs the plug/unplug observer (replacing any previous); the stack borrows it. */
  void set_event_handler(event_fn fn RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept { event_ = fn; }

  /**
   * @brief The observer as a function of an object: `Fn` is `void (*)(T &, usb_event_kind, unsigned port,
   * reloco::optional<const usb_attached_device &>, const reloco::result<void> &) noexcept` (`T` may be const) and
   * gets @p ctx back typed. The stack borrows @p ctx.
   */
  template <auto Fn, typename T> void on_event(T &ctx RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    event_ = event_fn(reloco::nontype<Fn>, ctx);
  }

  /** @brief Calls `f()` every round of the reactor, until the stack is destroyed: service the controller
   * (complete finished transfers). */
  template <typename F> [[nodiscard]] reloco::result<void> poll_with(F &&f) noexcept {
    poller_.on_poll(std::forward<F>(f));
    poller_.start(io());
    return {};
  }

  /** @brief Spawns one watcher task per root port. `invalid_state` if already started. */
  [[nodiscard]] reloco::result<void> start() noexcept {
    if (running_)
      return reloco::unexpected(reloco::error::invalid_state);
    const unsigned n = hcd_.port_count();
    if (const auto r = ports_.try_resize(n); !r)
      return r;
    root_ports_ = n;
    for (unsigned p = 0; p < n; ++p) {
      auto h = reloco::unique_ptr<task_handle<>>::try_allocate(alloc_, io());
      reloco::result<void> st = h ? (*h)->spawn(port_loop(*this, p)) : reloco::unexpected(h.error());
      if (st)
        st = tasks_.try_push_back(std::move(*h));
      if (!st) {
        stop();
        return st;
      }
    }
    running_ = true;
    return {};
  }

  /** @brief Ends the watchers at once (not from inside one: an event handler) and detaches every device (their
   * coroutines get errors). Also done by the destructor. */
  void stop() noexcept {
    while (tasks_.size() != 0) // destroying a handle destroys its watcher
      tasks_.pop_back();
    for (std::size_t i = 0; i < ports_.size(); ++i)
      detach_port(i);
    enumerating_ = false; // The watcher that was at it is gone.
    running_ = false;
  }

  /** @brief Wake the watchers now (call from your root-hub/port-change handling, on the reactor's thread). */
  void notify_port_change() noexcept { change_.set(); }

  /** @brief The device currently attached to `port` (null if none). */
  [[nodiscard]] usb_device_ptr attached(unsigned port) const noexcept {
    return port < root_ports_ ? usb_device_ptr(ports_[port].dev) : usb_device_ptr{};
  }

  /** @brief The device on port @p port (0-based) of the hub @p hub (null if none). */
  [[nodiscard]] usb_device_ptr attached(const usb_attached_device &hub, unsigned port) const noexcept {
    for (std::size_t i = root_ports_; i < ports_.size(); ++i)
      if (ports_[i].hub && &*ports_[i].hub == &hub && ports_[i].port == port)
        return usb_device_ptr(ports_[i].dev);
    return usb_device_ptr{};
  }

private:
  /** A port of the root (the first `root_ports_` entries) or of a hub. A hub's entries are free again, for the next
   * hub, once it is gone: entries never move, so a port is known by its index. */
  struct port_state {
    usb_device_ptr hub; ///< Null for a root port.
    unsigned port = 0;
    usb_device_ptr dev;
    reloco::optional<std::size_t> driver{}; ///< Index into drivers_ (which may grow), not a pointer into it.
    bool failed = false;
  };

  static reloco::local_task<void> sleep_ms(const usb_stack &self, unsigned ms) noexcept {
    auto r = co_await reloco::io::sleep_for(self.io(), reloco::duration::from_millis(ms));
    (void)r;
  }

  void emit(usb_event_kind k, unsigned port, reloco::optional<const usb_attached_device &> d,
            const reloco::result<void> &st) noexcept {
    if (event_)
      (*event_)(k, port, d, st);
  }

  void detach_port(std::size_t index) noexcept {
    detach_one(index);
    // What is behind a hub goes with it. Devices are looked up again each time: detaching one runs its driver.
    for (bool found = true; found;) {
      found = false;
      for (std::size_t i = root_ports_; i < ports_.size() && !found; ++i) {
        if (!ports_[i].hub || !ports_[i].hub->gone())
          continue;
        found = true;
        detach_one(i);
        ports_[i] = port_state{};
      }
    }
  }

  void detach_one(std::size_t index) noexcept {
    port_state &ps = ports_[index];
    if (!ps.dev)
      return;
    const usb_device_ptr dev = std::exchange(ps.dev, usb_device_ptr{});
    const reloco::optional<std::size_t> drv = ps.driver.take();
    host_.release(dev->device()); // the address is free for the next device right away
    if (drv) {
      const usb_driver &d = drivers_[*drv];
      d.detached(*dev);
    }
    emit(usb_event_kind::detached, dev->port(), *dev, {});
    dev->gate_.disconnect(); // fails transfers in flight: driver coroutines resume with errors
    dev->gone_event_.set();
  }

  // Runs a driver coroutine on a handle of the stack's (one that has finished, or a new one), so the coroutines
  // that are still running end with the stack.
  reloco::result<void> spawn_driver(reloco::local_task<void> t RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    for (std::size_t i = 0; i < driver_tasks_.size(); ++i)
      if (!driver_tasks_[i]->running())
        return driver_tasks_[i]->spawn(std::move(t));
    auto h = reloco::unique_ptr<task_handle<>>::try_allocate(alloc_, io());
    if (!h)
      return reloco::unexpected(h.error());
    if (auto st = (*h)->spawn(std::move(t)); !st)
      return st;
    return driver_tasks_.try_push_back(std::move(*h)); // on failure the handle ends the task it just got
  }

  /** @p hub: the hub the port belongs to; none for a root port. */
  reloco::local_task<void> attach_port(std::size_t index, reloco::optional<const usb::usb_hub &> hub) noexcept {
    const usb_device_ptr parent = ports_[index].hub;
    const unsigned port = ports_[index].port;
    const unsigned root = parent ? parent->port() : port;
    while (enumerating_) // enumeration uses address 0: one device at a time
      co_await reloco::io::schedule(io());
    if (parent && parent->gone())
      co_return;
    enumerating_ = true;
    reloco::result<void> st{};
    usb_device_ptr dev;
    do {
      auto p = reloco::try_allocate_shared<usb_attached_device>(alloc_, io(), hcd_, alloc_, root);
      if (!p) {
        st = reloco::unexpected(p.error());
        break;
      }
      dev = std::move(*p);
      if (st = dev.try_get_mut().value().init(cfg_.max_config_bytes); !st) // just made: nothing else holds it
        break;
      if (hub)
        st = co_await hub->enumerate(host_, port, dev->device());
      else
        st = co_await host_.enumerate(port, dev->device());
      if (!st)
        host_.release(dev->device());
    } while (false);
    enumerating_ = false;
    if (parent && parent->gone()) { // the hub went meanwhile, and its ports with it
      if (st)
        host_.release(dev->device());
      co_return;
    }
    // The port is re-read at each use: emit(), spawn_driver() and detach_port() take the whole stack.
    if (!st) {
      ports_[index].failed = true; // do not retry until the device is unplugged
      emit(usb_event_kind::enumeration_failed, root, reloco::nullopt, st);
      co_return;
    }

    ports_[index].dev = usb_device_ptr(dev); // shared ownership: the port and the drivers each hold a reference
    // The driver tasks share the stack, which owns them (driver_tasks_): they borrow it unchecked.
    reloco::optional<const usb_stack &> self;
    RELOCO_UNSAFE("a pinned owner of its driver tasks: it ends them (stop() in its destructor) before its members go, "
                  "and it does not move (copy and move deleted)") {
      self = reloco::unsafe_unbound(reloco::optional<const usb_stack &>(*this));
    }
    for (std::size_t i = 0; i < drivers_.size(); ++i) {
      // A copy of the handle: attach lends it the whole stack, which may add drivers (and move drivers_).
      const usb_driver d = drivers_[i];
      if (!d.matches(dev->device()))
        continue;
      const auto started = spawn_driver(d.attach(*self, usb_device_ptr(dev)));
      if (spawned(index, root, started)) {
        ports_[index].driver = i;
        emit(usb_event_kind::attached, root, *dev, {});
      }
      co_return;
    }
    if (usb::usb_hub::matches(dev->device())) {
      reloco::optional<usb_stack &> stack;
      RELOCO_UNSAFE("a hub's task is one of driver_tasks_, as above; tasks run one at a time on the reactor") {
        stack = reloco::unsafe_unbound(reloco::optional<usb_stack &>(*this));
      }
      const auto started = spawn_driver(hub_loop(*stack, usb_device_ptr(dev)));
      if (spawned(index, root, started))
        emit(usb_event_kind::attached, root, *dev, {});
      co_return;
    }
    emit(usb_event_kind::unclaimed, root, *dev, {});
  }

  /** Gives the device up if its task did not start. */
  [[nodiscard]] bool spawned(std::size_t index, unsigned root, const reloco::result<void> &st) noexcept {
    if (st)
      return true;
    detach_port(index);
    ports_[index].failed = true;
    emit(usb_event_kind::enumeration_failed, root, reloco::nullopt, st);
    return false;
  }

  /** The entry for port @p port of @p hub. */
  [[nodiscard]] reloco::result<std::size_t> add_port(const usb_device_ptr &hub, unsigned port) noexcept {
    std::size_t i = root_ports_;
    while (i < ports_.size() && ports_[i].hub)
      ++i;
    if (i == ports_.size())
      if (const auto r = ports_.try_push_back(port_state{}); !r)
        return reloco::unexpected(r.error());
    ports_[i].hub = usb_device_ptr(hub);
    ports_[i].port = port;
    return i;
  }

  // Manages a hub until it is gone; detach_port then detaches what was behind it.
  static reloco::local_task<void> hub_loop(usb_stack &s, usb_device_ptr dev RELOCO_LIFETIME_CAPTURE_BY(s)) noexcept {
    const usb::usb_hub hub(dev->device());
    co_await co_await hub.start(s.host_);
    reloco::array<std::size_t, usb::usb_hub::max_ports> index{};
    for (unsigned p = 0; p < hub.port_count(); ++p) {
      if (dev->gone())
        co_return;
      const auto i = s.add_port(dev, p);
      if (!i)
        co_await reloco::unexpected(i.error());
      index[p] = *i;
    }
    for (std::uint32_t look = ~std::uint32_t{0};;) {
      for (unsigned p = 0; p < hub.port_count(); ++p) {
        if ((look & (1u << p)) == 0)
          continue;
        const auto st = co_await hub.port_status(p);
        if (dev->gone())
          co_return;
        if (!st)
          continue;
        if (s.ports_[index[p]].dev && (!st->connected || st->changed))
          s.detach_port(index[p]);
        if (!st->connected)
          s.ports_[index[p]].failed = false;
        if (!st->connected || s.ports_[index[p]].dev || s.ports_[index[p]].failed)
          continue;
        (void)co_await sleep_ms(s, s.cfg_.debounce_ms);
        const auto again = co_await hub.port_status(p);
        if (dev->gone())
          co_return;
        if (again && again->connected)
          (void)co_await s.attach_port(index[p], hub);
        if (dev->gone())
          co_return;
      }
      const auto changed = co_await hub.wait_change();
      if (dev->gone())
        co_return;
      look = ~std::uint32_t{0};
      if (changed)
        look = *changed;
      else
        (void)co_await sleep_ms(s, s.cfg_.poll_ms); // The status endpoint fails: look at every port now and then.
    }
  }

  static reloco::local_task<void> port_loop(usb_stack &s, unsigned port) noexcept {
    s.ports_[port].port = port;
    for (;;) {
      auto st = s.hcd_.port_status(port);
      if (st) {
        // A change flag while a device is present means unplug (maybe followed by a quick re-plug).
        if (s.ports_[port].dev && (!st->connected || st->changed))
          s.detach_port(port);
        // Looked up after detach_port, which writes the stack: a reference held across it would alias it.
        port_state &ps = s.ports_[port];
        if (!st->connected)
          ps.failed = false;
        if (st->connected && !ps.dev && !ps.failed) {
          (void)co_await reloco::io::sleep_for(s.io(), reloco::duration::from_millis(s.cfg_.debounce_ms));
          auto again = s.hcd_.port_status(port);
          if (again && again->connected)
            (void)co_await s.attach_port(port, reloco::nullopt);
        }
      }
      (void)co_await reloco::io::with_timeout(
          s.io(), reloco::duration::from_millis(s.cfg_.poll_ms),
          [&s](const auto &sig) noexcept { return reloco::io::wait_event(s.io(), s.change_, sig); });
      s.change_.reset();
    }
  }

  reloco::value_ptr<const reactor> io_;
  hw::usb_host_controller_ref hcd_;
  usb_stack_config cfg_;
  reloco::allocator_ref alloc_;
  usb::usb_host host_;
  reloco::vector<usb_driver> drivers_;
  reloco::vector<port_state> ports_;
  unsigned root_ports_ = 0;
  reactor::event change_;
  reloco::optional<event_fn> event_{};

  bool running_ = false;
  bool enumerating_ = false;
  // Last: destroyed first, so the poller and the watchers end before the state they use goes (stop() does too).
  reactor::poller poller_{};
  reloco::vector<reloco::unique_ptr<task_handle<>>> tasks_;
  reloco::vector<reloco::unique_ptr<task_handle<>>> driver_tasks_; // last: the drivers end first
};

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
