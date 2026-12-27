// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gadget.hpp
 * @brief `structo::usb::usb_gadget`: the board as a USB device. It answers the host's standard requests and offers one
 * or more functions: a serial port (`gadget_serial.hpp`), a disk (`gadget_disk.hpp`) or your own. C++20 only.
 *
 * @code
 * structo::usb::usb_serial_function<> serial;
 * structo::usb::gadget_identity id;
 * id.vendor_id = 0x1209;                              // yours: the host picks drivers and names by these
 * id.product_id = 0x0001;
 * id.product = "Console";
 * reloco::array<std::uint8_t, 256> descriptors;       // the configuration descriptor is built here
 * structo::usb::usb_gadget gadget(udc_ref, id, descriptors.as_span());
 * (void)gadget.add(serial);
 * // on the reactor: gadget.run(), serial.run_rx(), serial.run_tx()
 * @endcode
 *
 * A function is any class with these `const` members (it is shared with its own tasks, so its state is in cells):
 * @code
 * // Appends the function's interfaces and endpoints. Called whenever the host asks, so it must always write the same.
 * reloco::result<void> describe(structo::usb::descriptor_writer &w) const noexcept;
 * // The host chose the configuration, and the endpoints work: `pipes` has them in the order describe() added them. And
 * // the opposite: transfers in flight end with `cancelled` right after disable().
 * void enable(const structo::hw::usb_device_controller_ref &controller,
 *             const structo::usb::function_pipes &pipes) const noexcept;
 * void disable() const noexcept;
 * // A class or vendor request to one of its interfaces. To the device: `data` is what the host sent. To the host:
 * write
 * // the answer into `data` and return its size. An error refuses the request.
 * reloco::result<std::size_t> control(const structo::hw::usb_setup_packet &s,
 *                                     reloco::span<std::uint8_t> data) const noexcept;
 * @endcode
 *
 * The gadget, its functions and the controller's interrupt handler must not run at the same time: run them all on one
 * core, with that interrupt masked while a task runs, or call the controller's `poll()` from the reactor.
 */

#include "../hw/usb_device_controller_ref.hpp"
#include "event.hpp"
#include "usb_defs.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/static_ref.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::usb {

/** @brief How the device introduces itself. Strings are ASCII; an empty one is left out. */
struct RELOCO_POINTER gadget_identity {
  std::uint16_t vendor_id = 0;
  std::uint16_t product_id = 0;
  std::uint16_t release = 0x0100; ///< bcdDevice.
  reloco::string_view manufacturer{};
  reloco::string_view product{};
  reloco::string_view serial{}; ///< Hosts tell equal devices apart by it. Disks need 12 or more hex digits.
  std::uint16_t max_power_ma = 100;
  bool self_powered = false;
};

/** @brief Builds a configuration descriptor. Interfaces and endpoints are numbered in the order they are added. */
class RELOCO_POINTER descriptor_writer {
public:
  static constexpr std::size_t max_pipes = 12;

  descriptor_writer(reloco::span<std::uint8_t> out RELOCO_LIFETIMEBOUND, hw::usb_speed speed,
                    hw::usb_device_limits limits) noexcept
      : out_(out), speed_(speed), limits_(limits) {}

  /** @brief Groups the next @p interfaces interfaces into one function, as a function with more than one needs. */
  void association(std::uint8_t interfaces, std::uint8_t cls, std::uint8_t subclass, std::uint8_t protocol) noexcept {
    put({8, descriptor_type::interface_association, interfaces_, interfaces, cls, subclass, protocol, 0});
  }
  /** @brief Starts an interface; the endpoints and `raw` descriptors that follow belong to it. Returns its number. */
  std::uint8_t interface(std::uint8_t cls, std::uint8_t subclass, std::uint8_t protocol) noexcept {
    count_at_ = size_ + 4;
    put({9, descriptor_type::interface, interfaces_, 0, 0, cls, subclass, protocol, 0});
    return interfaces_++;
  }
  /** @brief Appends a class descriptor as it is. */
  void raw(reloco::span<const std::uint8_t> descriptor) noexcept {
    if (descriptor.size() > out_.size() - size_) {
      failed_ = true;
      return;
    }
    for (const std::uint8_t b : descriptor)
      out_[size_++] = b;
  }

  /** @brief A bulk endpoint, with the packet size of the current speed. */
  void bulk(hw::usb_direction d) noexcept {
    endpoint(hw::usb_transfer_type::bulk, d, speed_ == hw::usb_speed::high ? 512 : 64, 0);
  }
  /** @brief An interrupt endpoint that the host asks every @p ms milliseconds. */
  void interrupt(hw::usb_direction d, std::uint16_t max_packet, std::uint8_t ms) noexcept {
    std::uint8_t interval = ms;
    if (speed_ == hw::usb_speed::high) { // 2^(n-1) microframes
      interval = 4;
      while (interval < 16 && (1u << (interval - 3)) <= ms)
        ++interval;
    }
    endpoint(hw::usb_transfer_type::interrupt, d, max_packet, interval);
  }

  [[nodiscard]] std::uint8_t interface_count() const noexcept { return interfaces_; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t pipe_count() const noexcept { return pipe_count_; }
  [[nodiscard]] hw::usb_pipe pipe(std::size_t i) const noexcept { return pipes_[i]; }
  /** @brief `error::capacity_exceeded` if the buffer or the controller's endpoints did not suffice. */
  [[nodiscard]] reloco::result<void> status() const noexcept {
    if (failed_)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    return {};
  }

private:
  template <std::size_t N> void put(const std::uint8_t (&b)[N]) noexcept { raw(reloco::span<const std::uint8_t>(b)); }

  void endpoint(hw::usb_transfer_type type, hw::usb_direction d, std::uint16_t max_packet,
                std::uint8_t interval) noexcept {
    const bool in = d == hw::usb_direction::in;
    std::uint8_t &used = in ? in_used_ : out_used_;
    if (used == (in ? limits_.in_endpoints : limits_.out_endpoints) || pipe_count_ == max_pipes || count_at_ >= size_) {
      failed_ = true;
      return;
    }
    hw::usb_pipe p;
    p.endpoint = ++used;
    p.direction = d;
    p.type = type;
    p.max_packet = max_packet;
    p.speed = speed_;
    p.interval = interval;
    put({7, descriptor_type::endpoint, static_cast<std::uint8_t>(p.endpoint | (in ? 0x80 : 0)),
         static_cast<std::uint8_t>(type), static_cast<std::uint8_t>(max_packet),
         static_cast<std::uint8_t>(max_packet >> 8), interval});
    ++out_[count_at_];
    pipes_[pipe_count_++] = p;
  }

  reloco::span<std::uint8_t> out_;
  std::size_t size_ = 0;
  std::size_t count_at_ = 0; ///< bNumEndpoints of the current interface.
  hw::usb_speed speed_;
  hw::usb_device_limits limits_;
  std::uint8_t interfaces_ = 0;
  std::uint8_t in_used_ = 0;
  std::uint8_t out_used_ = 0;
  bool failed_ = false;
  std::size_t pipe_count_ = 0;
  reloco::array<hw::usb_pipe, max_pipes> pipes_{};
};

/** @brief The endpoints of one function, in the order it described them. */
class RELOCO_POINTER function_pipes {
public:
  explicit function_pipes(reloco::span<const reloco::cell<hw::usb_pipe>> pipes RELOCO_LIFETIMEBOUND) noexcept
      : pipes_(pipes) {}
  [[nodiscard]] std::size_t size() const noexcept { return pipes_.size(); }
  [[nodiscard]] hw::usb_pipe operator[](std::size_t i) const noexcept { return pipes_[i].get(); }

private:
  reloco::span<const reloco::cell<hw::usb_pipe>> pipes_;
};

/** @brief Type-erased, non-owning handle over a function; see the file-level docs for what a function is. */
class RELOCO_POINTER usb_function_ref {
public:
  struct vtable {
    reloco::result<void> (*describe)(const void *ctx, descriptor_writer &w) noexcept {};
    void (*enable)(const void *ctx, const hw::usb_device_controller_ref &c, const function_pipes &p) noexcept {};
    void (*disable)(const void *ctx) noexcept {};
    reloco::result<std::size_t> (*control)(const void *ctx, const hw::usb_setup_packet &s,
                                           reloco::span<std::uint8_t> data) noexcept {};
  };

  constexpr usb_function_ref() noexcept = default;
  template <typename Function>
  explicit usb_function_ref(const Function &f RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : ctx_(&f), vtbl_(reloco::static_ptr<const vtable>::template of<s_vtbl<Function>>()) {}

  [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(vtbl_); }
  [[nodiscard]] reloco::result<void> describe(descriptor_writer &w) const noexcept {
    return vtbl_->describe(ctx_.get(), w);
  }
  void enable(const hw::usb_device_controller_ref &c, const function_pipes &p) const noexcept {
    vtbl_->enable(ctx_.get(), c, p);
  }
  void disable() const noexcept { vtbl_->disable(ctx_.get()); }
  [[nodiscard]] reloco::result<std::size_t> control(const hw::usb_setup_packet &s,
                                                    reloco::span<std::uint8_t> data) const noexcept {
    return vtbl_->control(ctx_.get(), s, data);
  }

private:
  template <typename Function> struct entries {
    static const Function &self(const void *c RELOCO_LIFETIMEBOUND) noexcept {
      return ::structo::detail::erased_as<Function>(c);
    }
    static reloco::result<void> describe(const void *c, descriptor_writer &w) noexcept { return self(c).describe(w); }
    static void enable(const void *c, const hw::usb_device_controller_ref &r, const function_pipes &p) noexcept {
      self(c).enable(r, p);
    }
    static void disable(const void *c) noexcept { self(c).disable(); }
    static reloco::result<std::size_t> control(const void *c, const hw::usb_setup_packet &s,
                                               reloco::span<std::uint8_t> data) noexcept {
      return self(c).control(s, data);
    }
  };
  template <typename Function>
  static constexpr vtable s_vtbl{&entries<Function>::describe, &entries<Function>::enable, &entries<Function>::disable,
                                 &entries<Function>::control};

  reloco::value_ptr<const void> ctx_{};
  reloco::static_ptr<const vtable> vtbl_{};
};

/** @brief The device: endpoint 0 and the configuration. Shared by its task and whoever asks for its state. */
class RELOCO_POINTER usb_gadget {
public:
  static constexpr std::size_t max_functions = 4;

  /** @param descriptors where descriptors are built and requests answered: the configuration descriptor (a serial port
   * takes 75 bytes, a disk 32), and at least 128 bytes. */
  usb_gadget(hw::usb_device_controller_ref controller RELOCO_LIFETIMEBOUND, const gadget_identity &id,
             reloco::span<std::uint8_t> descriptors RELOCO_LIFETIMEBOUND) noexcept
      : ctrl_(controller), id_(id), buffer_(descriptors) {}
  usb_gadget(const usb_gadget &) = delete;
  usb_gadget &operator=(const usb_gadget &) = delete;
  ~usb_gadget() { stop(); }

  /** @brief Adds a function. Before `run()`. */
  template <typename Function>
  [[nodiscard]] reloco::result<void> add(const Function &f RELOCO_LIFETIME_CAPTURE_BY_THIS) const noexcept {
    const std::size_t n = function_count_.get();
    if (running_.get())
      return reloco::unexpected(reloco::error::invalid_state);
    if (n == max_functions)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    entry e;
    e.function = usb_function_ref(f);
    functions_[n].set(e);
    function_count_.set(n + 1);
    return {};
  }

  /**
   * @brief Goes on the bus and serves the host until `stop()`. Errors: `invalid_state` without a function or if it
   * already runs, `capacity_exceeded` if the functions need more endpoints or room for descriptors than there is.
   */
  [[nodiscard]] reloco::local_task<void> run() const noexcept {
    if (running_.get() || function_count_.get() == 0)
      co_await reloco::unexpected(reloco::error::invalid_state);
    if (buffer_.size() < 128)
      co_await reloco::unexpected(reloco::error::capacity_exceeded);
    speed_.set(ctrl_.limits().max_speed);
    co_await build(speed_.get(), descriptor_type::configuration);
    if (speed_.get() == hw::usb_speed::high)
      co_await build(hw::usb_speed::full, descriptor_type::configuration);
    running_.set(true);
    if (const auto r = ctrl_.connect(handlers()); !r) {
      running_.set(false);
      co_await reloco::unexpected(r.error());
    }
    while (running_.get()) {
      if (reset_.replace(false)) {
        (void)configure(0);
        continue;
      }
      const auto s = setup_.replace(reloco::nullopt);
      if (!s) {
        co_await wake_.wait();
        continue;
      }
      const auto served = co_await serve(*s);
      // Cancelled: the host gave up on the request, and the next one must not be refused.
      if (!served && served.error() != reloco::error::operation_canceled)
        halt_control();
    }
  }

  /** @brief Leaves the bus and ends `run()`. */
  void stop() const noexcept {
    if (!running_.replace(false))
      return;
    ctrl_.disconnect();
    (void)configure(0);
    wake_.notify();
  }

  /** @brief Whether the host has chosen the configuration: the functions work. */
  [[nodiscard]] bool configured() const noexcept { return configuration_.get() != 0; }
  [[nodiscard]] bool suspended() const noexcept { return suspended_.get(); }
  [[nodiscard]] hw::usb_speed speed() const noexcept { return speed_.get(); }

private:
  struct RELOCO_POINTER entry {
    usb_function_ref function{};
    std::uint8_t first_interface = 0;
    std::uint8_t interfaces = 0;
    std::uint8_t first_pipe = 0;
    std::uint8_t pipes = 0;
  };

  // ---- events, from the controller's interrupt ----

  [[nodiscard]] hw::usb_device_handlers handlers() const noexcept {
    RELOCO_UNSAFE("the controller keeps these until disconnect(), which stop() calls before the gadget goes; the "
                  "gadget does not move (copy and move deleted)") {
      const usb_gadget &self = *reloco::unsafe_unbound(this);
      return {reloco::function_ref<void(const hw::usb_setup_packet &)>(reloco::nontype<&usb_gadget::on_setup>, self),
              reloco::function_ref<void(hw::usb_bus_event, hw::usb_speed)>(reloco::nontype<&usb_gadget::on_bus>, self)};
    }
  }
  static void on_setup(const usb_gadget &g, const hw::usb_setup_packet &s) noexcept {
    g.setup_.set(reloco::optional<hw::usb_setup_packet>(s));
    g.wake_.notify();
  }
  static void on_bus(const usb_gadget &g, hw::usb_bus_event e, hw::usb_speed speed) noexcept {
    g.suspended_.set(e == hw::usb_bus_event::suspend);
    if (e != hw::usb_bus_event::reset && e != hw::usb_bus_event::disconnect)
      return;
    if (e == hw::usb_bus_event::reset)
      g.speed_.set(speed);
    g.setup_.set(reloco::nullopt);
    g.reset_.set(true);
    g.wake_.notify();
  }

  // ---- endpoint 0 ----

  [[nodiscard]] static hw::usb_pipe control_pipe(hw::usb_direction d) noexcept {
    hw::usb_pipe p;
    p.type = hw::usb_transfer_type::bulk; // each stage is a transfer of its own: see usb_device_controller_ref.hpp
    p.direction = d;
    p.max_packet = 64;
    return p;
  }
  void halt_control() const noexcept { ctrl_.set_halt(control_pipe(hw::usb_direction::in), true); }

  /** One request; an error refuses it. */
  [[nodiscard]] reloco::local_task<void> serve(hw::usb_setup_packet s) const noexcept {
    constexpr auto in = hw::usb_direction::in, out = hw::usb_direction::out;
    if (s.device_to_host()) {
      const std::size_t n = co_await answer(s);
      const std::size_t size = n < s.length ? n : s.length;
      co_await (co_await ctrl_.in(control_pipe(in), buffer_.first(size))).to_result();
      // The host knows the end of an answer shorter than it asked for by a short packet.
      if (size < s.length && size % 64 == 0 && size != 0)
        co_await (co_await ctrl_.in(control_pipe(in), {})).to_result();
      co_await (co_await ctrl_.out(control_pipe(out), {})).to_result();
      co_return;
    }
    if (s.length > buffer_.size())
      co_await reloco::unexpected(reloco::error::capacity_exceeded);
    const auto data = buffer_.first(s.length);
    if (s.length != 0) {
      const hw::usb_completion c = co_await ctrl_.out(control_pipe(out), data);
      if (!c.ok() || c.actual != s.length)
        co_await reloco::unexpected(reloco::error::io_error);
    }
    co_await obey(s, data);
    co_await (co_await ctrl_.in(control_pipe(in), {})).to_result();
  }

  /** Writes the answer to @p s into the buffer. */
  [[nodiscard]] reloco::result<std::size_t> answer(const hw::usb_setup_packet &s) const noexcept {
    if ((s.request_type & 0x60) != 0) {
      const auto f = function_of(s);
      if (!f)
        return reloco::unexpected(reloco::error::not_found);
      return f->control(s, buffer_.first(s.length < buffer_.size() ? s.length : buffer_.size()));
    }
    switch (s.request) {
    case request::get_descriptor:
      return descriptor(static_cast<std::uint8_t>(s.value >> 8), static_cast<std::uint8_t>(s.value));
    case request::get_configuration:
      buffer_[0] = configuration_.get();
      return std::size_t{1};
    case request::get_interface:
      if (!configured() || s.index >= interfaces_.get())
        return reloco::unexpected(reloco::error::not_found);
      buffer_[0] = 0;
      return std::size_t{1};
    case request::get_status: {
      buffer_[0] = 0;
      buffer_[1] = 0;
      if (s.request_type == request_type::standard_in_device) {
        buffer_[0] = id_.self_powered ? 1 : 0;
      } else if (s.request_type == request_type::standard_in_endpoint && (s.index & 0x0F) != 0) {
        const auto p = pipe_at(s.index);
        if (!p)
          return reloco::unexpected(reloco::error::not_found);
        buffer_[0] = ctrl_.halted(*p) ? 1 : 0;
      }
      return std::size_t{2};
    }
    default:
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
  }

  /** Does what @p s asks for, before the status stage says so. */
  [[nodiscard]] reloco::result<void> obey(const hw::usb_setup_packet &s,
                                          reloco::span<std::uint8_t> data) const noexcept {
    if ((s.request_type & 0x60) != 0) {
      const auto f = function_of(s);
      if (!f)
        return reloco::unexpected(reloco::error::not_found);
      if (const auto r = f->control(s, data); !r)
        return reloco::unexpected(r.error());
      return {};
    }
    switch (s.request) {
    case request::set_address:
      if (s.value > 127)
        return reloco::unexpected(reloco::error::invalid_argument);
      ctrl_.set_address(static_cast<std::uint8_t>(s.value));
      return {};
    case request::set_configuration:
      if (s.value > 1)
        return reloco::unexpected(reloco::error::invalid_argument);
      return configure(static_cast<std::uint8_t>(s.value));
    case request::clear_feature:
    case request::set_feature: {
      if (s.request_type != request_type::standard_out_endpoint || s.value != feature_endpoint_halt)
        return reloco::unexpected(reloco::error::unsupported_operation);
      if ((s.index & 0x0F) == 0)
        return {};
      const auto p = pipe_at(s.index);
      if (!p)
        return reloco::unexpected(reloco::error::not_found);
      ctrl_.set_halt(*p, s.request == request::set_feature);
      return {};
    }
    default: // SET_INTERFACE too: without alternate settings a device may refuse it (USB 2.0, 9.4.10)
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
  }

  [[nodiscard]] reloco::optional<usb_function_ref> function_of(const hw::usb_setup_packet &s) const noexcept {
    const std::uint8_t itf = static_cast<std::uint8_t>(s.index);
    if ((s.request_type & 0x1F) == 1)
      for (std::size_t i = 0; i < function_count_.get(); ++i) {
        const entry e = functions_[i].get();
        if (itf >= e.first_interface && itf - e.first_interface < e.interfaces)
          return e.function;
      }
    return reloco::nullopt;
  }

  [[nodiscard]] reloco::optional<hw::usb_pipe> pipe_at(std::uint16_t address) const noexcept {
    for (std::size_t i = 0; i < pipe_count_.get(); ++i) {
      const hw::usb_pipe p = pipes_[i].get();
      if (p.endpoint == (address & 0x0F) && (p.direction == hw::usb_direction::in) == ((address & 0x80) != 0))
        return p;
    }
    return reloco::nullopt;
  }

  // ---- descriptors ----

  [[nodiscard]] reloco::result<std::size_t> descriptor(std::uint8_t type, std::uint8_t index) const noexcept {
    const bool high = ctrl_.limits().max_speed == hw::usb_speed::high;
    const hw::usb_speed other = speed_.get() == hw::usb_speed::high ? hw::usb_speed::full : hw::usb_speed::high;
    switch (type) {
    case descriptor_type::device: {
      const auto lo = [](std::uint16_t v) noexcept { return static_cast<std::uint8_t>(v); };
      const auto hi = [](std::uint16_t v) noexcept { return static_cast<std::uint8_t>(v >> 8); };
      // Class 0xEF, 2, 1: the interfaces are grouped by association descriptors.
      return put(reloco::array<std::uint8_t, 18>{18, descriptor_type::device, 0x00, 0x02, 0xEF, 2, 1, 64,
                                                 lo(id_.vendor_id), hi(id_.vendor_id), lo(id_.product_id),
                                                 hi(id_.product_id), lo(id_.release), hi(id_.release),
                                                 static_cast<std::uint8_t>(id_.manufacturer.empty() ? 0 : 1),
                                                 static_cast<std::uint8_t>(id_.product.empty() ? 0 : 2),
                                                 static_cast<std::uint8_t>(id_.serial.empty() ? 0 : 3), 1});
    }
    case descriptor_type::device_qualifier: // full-speed devices do not have one, and say so by refusing
      if (!high)
        return reloco::unexpected(reloco::error::unsupported_operation);
      return put(
          reloco::array<std::uint8_t, 10>{10, descriptor_type::device_qualifier, 0x00, 0x02, 0xEF, 2, 1, 64, 1, 0});
    case descriptor_type::configuration:
    case descriptor_type::other_speed_configuration:
      if (index != 0 || (type == descriptor_type::other_speed_configuration && !high))
        return reloco::unexpected(reloco::error::not_found);
      return build(type == descriptor_type::configuration ? speed_.get() : other, type);
    case descriptor_type::string:
      switch (index) {
      case 0:
        return put(reloco::array<std::uint8_t, 4>{4, descriptor_type::string, 0x09, 0x04}); // English (US)
      case 1:
        return string(id_.manufacturer);
      case 2:
        return string(id_.product);
      case 3:
        return string(id_.serial);
      default:
        return reloco::unexpected(reloco::error::not_found);
      }
    default:
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
  }

  template <std::size_t N>
  [[nodiscard]] reloco::result<std::size_t> put(const reloco::array<std::uint8_t, N> &d) const noexcept {
    for (std::size_t i = 0; i < N; ++i)
      buffer_[i] = d[i];
    return N;
  }

  [[nodiscard]] reloco::result<std::size_t> string(reloco::string_view s) const noexcept {
    if (s.empty())
      return reloco::unexpected(reloco::error::not_found);
    std::size_t n = 2;
    for (const char c : s) {
      if (n + 2 > buffer_.size() || n + 2 > 254)
        break;
      buffer_[n++] = static_cast<std::uint8_t>(c);
      buffer_[n++] = 0;
    }
    buffer_[0] = static_cast<std::uint8_t>(n);
    buffer_[1] = descriptor_type::string;
    return n;
  }

  /** Builds the configuration descriptor for @p speed in the buffer, and notes the endpoints of the current speed. */
  [[nodiscard]] reloco::result<std::size_t> build(hw::usb_speed speed, std::uint8_t type) const noexcept {
    descriptor_writer w(buffer_, speed, ctrl_.limits());
    const auto units = static_cast<std::uint8_t>(id_.max_power_ma > 500 ? 250 : (id_.max_power_ma + 1) / 2);
    w.raw(reloco::array<std::uint8_t, 9>{9, type, 0, 0, 0, 1, 0,
                                         static_cast<std::uint8_t>(id_.self_powered ? 0xC0 : 0x80), units}
              .as_span());
    for (std::size_t i = 0; i < function_count_.get(); ++i) {
      entry e = functions_[i].get();
      e.first_interface = w.interface_count();
      e.first_pipe = static_cast<std::uint8_t>(w.pipe_count());
      RELOCO_RETURN_IF_ERROR(e.function.describe(w));
      e.interfaces = static_cast<std::uint8_t>(w.interface_count() - e.first_interface);
      e.pipes = static_cast<std::uint8_t>(w.pipe_count() - e.first_pipe);
      functions_[i].set(e);
    }
    RELOCO_RETURN_IF_ERROR(w.status());
    interfaces_.set(w.interface_count());
    const std::size_t size = w.size();
    if (speed == speed_.get()) {
      pipe_count_.set(w.pipe_count());
      for (std::size_t i = 0; i < w.pipe_count(); ++i)
        pipes_[i].set(w.pipe(i));
    }
    buffer_[2] = static_cast<std::uint8_t>(size);
    buffer_[3] = static_cast<std::uint8_t>(size >> 8);
    buffer_[4] = interfaces_.get();
    return size;
  }

  reloco::result<void> configure(std::uint8_t value) const noexcept {
    // Choosing the configuration again also starts it afresh.
    if (configuration_.replace(0) != 0) {
      for (std::size_t i = 0; i < function_count_.get(); ++i)
        functions_[i].get().function.disable();
      for (std::size_t i = 0; i < pipe_count_.get(); ++i)
        ctrl_.close(pipes_[i].get());
    }
    if (value == 0)
      return {};
    RELOCO_RETURN_IF_ERROR(build(speed_.get(), descriptor_type::configuration));
    for (std::size_t i = 0; i < pipe_count_.get(); ++i)
      if (const auto r = ctrl_.open(pipes_[i].get()); !r) {
        while (i-- > 0)
          ctrl_.close(pipes_[i].get());
        return r;
      }
    configuration_.set(value);
    for (std::size_t i = 0; i < function_count_.get(); ++i) {
      const entry e = functions_[i].get();
      e.function.enable(ctrl_, function_pipes(pipes_.as_span().subspan(e.first_pipe, e.pipes)));
    }
    return {};
  }

  hw::usb_device_controller_ref ctrl_;
  gadget_identity id_;
  reloco::span<std::uint8_t> buffer_;
  reloco::array<reloco::cell<entry>, max_functions> functions_{};
  reloco::cell<std::size_t> function_count_{0};
  reloco::array<reloco::cell<hw::usb_pipe>, descriptor_writer::max_pipes> pipes_{};
  reloco::cell<std::size_t> pipe_count_{0};
  reloco::cell<std::uint8_t> interfaces_{0};
  reloco::cell<std::uint8_t> configuration_{0};
  reloco::cell<hw::usb_speed> speed_{hw::usb_speed::full};
  reloco::cell<bool> running_{false};
  reloco::cell<bool> suspended_{false};
  reloco::cell<bool> reset_{false};
  reloco::cell<reloco::optional<hw::usb_setup_packet>> setup_{};
  event wake_;
};

} // namespace structo::usb

#endif // RELOCO_HAS_COROUTINES
