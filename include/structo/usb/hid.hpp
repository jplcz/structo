// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file hid.hpp
 * @brief `structo::usb::usb_hid`: USB keyboards, mice, tablets and gamepads as `hw::input_device_ref`s. C++20 only.
 *
 * One object drives one HID interface; a device may have several (a wireless receiver: a keyboard and a mouse).
 *
 * @code
 * structo::usb::usb_hid<> hid;
 * reloco::array<std::uint8_t, 512> scratch;            // the report descriptor, during attach only
 * co_await co_await hid.attach(dev, scratch.as_span()); // the first HID interface; ..., 1) for the second
 * structo::usb::usb_hid_input port(hid);
 * structo::hw::input_device_ref input{port};           // use as any input device
 * co_await hid.run();                                  // until the device is gone
 * @endcode
 *
 * LEDs are sent by a second task, `run_leds()`; without it `set_leds` has no effect. Keyboards send no repeats: time
 * a held key yourself.
 */

#include "../hw/hid_report.hpp"
#include "../hw/input_device_ref.hpp"
#include "event.hpp"
#include "usb_host.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace structo::usb {

/** @brief HID class requests. */
namespace hid {
inline constexpr std::uint8_t set_report = 0x09;
inline constexpr std::uint8_t set_idle = 0x0A;
inline constexpr std::uint8_t set_protocol = 0x0B;
inline constexpr std::uint8_t subclass_boot = 1;
inline constexpr std::uint8_t protocol_keyboard = 1;
inline constexpr std::uint8_t protocol_mouse = 2;
inline constexpr std::uint16_t output_report = 0x0200;
} // namespace hid

/**
 * @brief The driver of one HID interface. Shared by its tasks and the `usb_hid_input`s that read it: every operation
 * takes it shared. The tasks may run in the controller's interrupt handler while one reader polls.
 * @tparam Queue events kept for the reader (a power of two). While less than half of it is free the device is not
 * asked for more, so nothing is lost: it reports the state it is in later.
 * @tparam MaxReport the longest input report.
 */
template <std::size_t Queue = 128, std::size_t MaxReport = 64, std::size_t MaxFields = 24>
class RELOCO_POINTER usb_hid {
  static_assert(Queue >= 32 && (Queue & (Queue - 1)) == 0, "usb_hid: Queue is a power of two, at least 32");

public:
  usb_hid() noexcept = default;
  usb_hid(const usb_hid &) = delete;
  usb_hid &operator=(const usb_hid &) = delete;

  /** @brief Whether the device has an HID interface (its @p nth, counted from 0). */
  [[nodiscard]] static bool matches(const usb_device &dev, unsigned nth = 0) noexcept {
    return dev.config().find_interface(usb_class::hid, any, any, 0, nth).has_value();
  }

  /**
   * @brief Takes the @p nth HID interface of @p dev: reads its report descriptor into @p scratch, which is free again
   * afterwards. Errors: `not_found` without such an interface, `unsupported_operation` if it is no input device the
   * decoder knows, `capacity_exceeded` if the descriptor does not fit @p scratch or the reports `MaxReport`.
   */
  [[nodiscard]] reloco::local_task<void> attach(const usb_device &dev RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                                reloco::span<std::uint8_t> scratch, unsigned nth = 0) const noexcept {
    const config_view cfg = dev.config();
    const auto itf = cfg.find_interface(usb_class::hid, any, any, 0, nth);
    if (!itf)
      co_await reloco::unexpected(itf.error());
    const auto in = itf->find_endpoint(hw::usb_transfer_type::interrupt, hw::usb_direction::in);
    if (!in || in->max_packet == 0)
      co_await reloco::unexpected(reloco::error::not_found);
    const bool boot = itf->subclass == hid::subclass_boot;

    std::size_t length = 0;
    if (const auto d = cfg.find_descriptor(*itf, descriptor_type::hid); d && d->size() >= 9)
      length = le16(d->subspan(7));
    if (length > scratch.size())
      co_await reloco::unexpected(reloco::error::capacity_exceeded);
    reloco::result<void> parsed = reloco::unexpected(reloco::error::unsupported_operation);
    if (length != 0) {
      const hw::usb_setup_packet get{request_type::standard_in_interface, request::get_descriptor,
                                     std::uint16_t{descriptor_type::hid_report} << 8, itf->number,
                                     static_cast<std::uint16_t>(length)};
      const auto n = co_await dev.control(get, scratch.first(length));
      if (n)
        parsed = decoder_.borrow_mut()->parse(scratch.first(*n));
      else if (!boot)
        co_await reloco::unexpected(n.error());
    }
    // A boot device whose descriptor makes no sense still has the reports the boot protocol prescribes.
    const bool boot_reports = !parsed && boot;
    if (boot_reports && itf->protocol == hid::protocol_keyboard)
      parsed = decoder_.borrow_mut()->parse(hw::hid::boot_keyboard_descriptor.as_span());
    else if (boot_reports && itf->protocol == hid::protocol_mouse)
      parsed = decoder_.borrow_mut()->parse(hw::hid::boot_mouse_descriptor.as_span());
    if (!parsed)
      co_await reloco::unexpected(parsed.error());
    if (decoder_.borrow()->max_input_size() > MaxReport)
      co_await reloco::unexpected(reloco::error::capacity_exceeded);

    if (boot) {
      const hw::usb_setup_packet protocol{request_type::class_out_interface, hid::set_protocol,
                                          static_cast<std::uint16_t>(boot_reports ? 0 : 1), itf->number, 0};
      const auto r = co_await dev.control(protocol);
      if (!r && boot_reports)
        co_await reloco::unexpected(r.error());
    }
    // Report changes only. Devices may refuse: then they repeat themselves, which changes nothing.
    const hw::usb_setup_packet idle{request_type::class_out_interface, hid::set_idle, 0, itf->number, 0};
    (void)co_await dev.control(idle);

    hw::input_capabilities caps = decoder_.borrow()->capabilities();
    caps.vendor_id = dev.descriptor().vendor_id;
    caps.product_id = dev.descriptor().product_id;
    caps.supports_callback = true;
    caps_.set(caps);
    interface_.set(itf->number);
    pipe_.set(dev.pipe_for(*in));
    dev_.set(dev);
    attached_.store(true, std::memory_order_release);
  }

  [[nodiscard]] bool attached() const noexcept { return attached_.load(std::memory_order_acquire); }

  /** @brief Ends the tasks; `run()` also does it once the device is gone. */
  void detach() const noexcept {
    attached_.store(false, std::memory_order_release);
    space_.notify();
    leds_kick_.notify();
  }

  /** @brief Reads reports into the queue until `detach()` or the device is gone; what was held down is released. */
  [[nodiscard]] reloco::local_task<void> run() const noexcept {
    const reloco::optional<const usb_device &> dev = dev_.get();
    if (!dev || !attached())
      co_await reloco::unexpected(reloco::error::not_initialized);
    const hw::usb_pipe pipe = pipe_.get();
    reloco::array<std::uint8_t, MaxReport> report{};
    // Whole packets: a device that sends more than its descriptor says is cut short, not a babble error.
    const std::size_t whole = (decoder_.borrow()->max_input_size() + pipe.max_packet - 1) / pipe.max_packet;
    const std::size_t size =
        reloco::saturating_product(whole, pipe.max_packet) < MaxReport ? whole * pipe.max_packet : MaxReport;
    while (attached()) {
      if (used() > Queue / 2) {
        co_await space_.wait();
        continue;
      }
      const hw::usb_completion c = co_await dev->controller().in(pipe, report.as_span().first(size));
      if (c.ok()) {
        decode(report.as_span().first(c.actual));
      } else if (c.status == hw::usb_status::stall) {
        if (!co_await dev->clear_halt(pipe))
          break;
      } else if (c.status != hw::usb_status::timeout) {
        break;
      }
    }
    release_keys();
    detach();
  }

  /** @brief Sends the LEDs `set_leds` asks for, until `detach()`. */
  [[nodiscard]] reloco::local_task<void> run_leds() const noexcept {
    const reloco::optional<const usb_device &> dev = dev_.get();
    if (!dev)
      co_await reloco::unexpected(reloco::error::not_initialized);
    std::uint16_t sent = 0xFFFF;
    while (attached()) {
      const std::uint8_t want = leds_.load(std::memory_order_acquire);
      if (want == sent) {
        co_await leds_kick_.wait();
        continue;
      }
      reloco::array<std::uint8_t, 8> report{};
      const auto n = decoder_.borrow()->led_report(want, report.as_span());
      if (!n)
        co_await reloco::unexpected(n.error());
      const hw::usb_setup_packet set{
          request_type::class_out_interface, hid::set_report,
          static_cast<std::uint16_t>(hid::output_report | decoder_.borrow()->led_report_id()), interface_.get(),
          static_cast<std::uint16_t>(*n)};
      (void)co_await dev->control(set, report.as_span().first(*n));
      sent = want;
    }
  }

  // The reader's side; usb_hid_input forwards to it.

  [[nodiscard]] hw::input_capabilities capabilities() const noexcept { return caps_.get(); }
  [[nodiscard]] bool event_ready() const noexcept { return used() != 0; }
  [[nodiscard]] reloco::result<hw::input_event> try_read_event() const noexcept {
    const std::size_t t = tail_.load(std::memory_order_relaxed);
    if (head_.load(std::memory_order_acquire) == t)
      return reloco::unexpected(reloco::error::try_again);
    const hw::input_event e = queue_[t & (Queue - 1)].get();
    tail_.store(t + 1, std::memory_order_release);
    space_.notify();
    return e;
  }
  [[nodiscard]] reloco::result<void> set_leds(std::uint8_t mask) const noexcept {
    if (!attached())
      return reloco::unexpected(reloco::error::not_initialized);
    leds_.store(mask, std::memory_order_release);
    leds_kick_.notify();
    return {};
  }
  [[nodiscard]] reloco::result<hw::input_abs_info> abs_info(hw::input_axis axis) const noexcept {
    return decoder_.borrow()->abs_info(axis);
  }
  /** @brief Calls @p cb from `run()` after a report brought events. */
  void set_callback(reloco::function_ref<void()> cb RELOCO_LIFETIME_CAPTURE_BY_THIS) const noexcept {
    callback_.set(reloco::optional<reloco::function_ref<void()>>(cb));
  }
  void clear_callback() const noexcept { callback_.set(reloco::nullopt); }

private:
  [[nodiscard]] std::size_t used() const noexcept {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }
  void push(const hw::input_event &e) const noexcept {
    const std::size_t h = head_.load(std::memory_order_relaxed);
    if (h - tail_.load(std::memory_order_acquire) == Queue)
      return;
    queue_[h & (Queue - 1)].set(e);
    head_.store(h + 1, std::memory_order_release);
  }
  void decode(reloco::span<const std::uint8_t> report) const noexcept {
    const std::size_t before = head_.load(std::memory_order_relaxed);
    decoder_.borrow_mut()->decode(report, [this](const hw::input_event &e) noexcept { push(e); });
    announce(before);
  }
  void release_keys() const noexcept {
    const std::size_t before = head_.load(std::memory_order_relaxed);
    decoder_.borrow_mut()->release_all([this](const hw::input_event &e) noexcept { push(e); });
    announce(before);
  }
  void announce(std::size_t before) const noexcept {
    if (head_.load(std::memory_order_relaxed) == before)
      return;
    if (const auto cb = callback_.get())
      (*cb)();
  }

  reloco::cell<reloco::optional<const usb_device &>> dev_{};
  reloco::cell<hw::usb_pipe> pipe_{};
  reloco::cell<std::uint8_t> interface_{0};
  reloco::cell<hw::input_capabilities> caps_{};
  reloco::ref_cell<hw::hid_decoder<MaxFields>> decoder_{};
  reloco::cell<reloco::optional<reloco::function_ref<void()>>> callback_{};
  mutable std::atomic<bool> attached_{false};
  mutable std::atomic<std::uint8_t> leds_{0};
  mutable std::atomic<std::size_t> head_{0};
  mutable std::atomic<std::size_t> tail_{0};
  reloco::array<reloco::cell<hw::input_event>, Queue> queue_{};
  event space_;
  event leds_kick_;
};

/** @brief The reader's end of a `usb_hid`: the backend to bind an `hw::input_device_ref` to. Use one per device. */
template <typename Hid> class RELOCO_POINTER usb_hid_input {
public:
  explicit usb_hid_input(const Hid &hid RELOCO_LIFETIMEBOUND) noexcept : hid_(hid) {}

  [[nodiscard]] const Hid &device() const noexcept RELOCO_LIFETIMEBOUND { return hid_; }

private:
  const Hid &hid_;
};

} // namespace structo::usb

namespace structo::hw {

template <typename Hid> struct input_traits<usb::usb_hid_input<Hid>> {
  using port = usb::usb_hid_input<Hid>;
  static input_capabilities capabilities(const port &p) noexcept { return p.device().capabilities(); }
  static reloco::result<bool> event_ready(port &p) noexcept { return p.device().event_ready(); }
  static reloco::result<input_event> try_read_event(port &p) noexcept { return p.device().try_read_event(); }
  static reloco::result<void> set_leds(port &p, std::uint8_t mask) noexcept { return p.device().set_leds(mask); }
  static reloco::result<input_abs_info> abs_info(port &p, input_axis a) noexcept { return p.device().abs_info(a); }
  static reloco::result<void> set_callback(port &p,
                                           reloco::function_ref<void()> cb RELOCO_LIFETIME_CAPTURE_BY(p)) noexcept {
    p.device().set_callback(cb);
    return {};
  }
  static reloco::result<void> clear_callback(port &p) noexcept {
    p.device().clear_callback();
    return {};
  }
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
