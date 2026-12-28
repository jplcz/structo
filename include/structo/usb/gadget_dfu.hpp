// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gadget_dfu.hpp
 * @brief New firmware over USB (DFU 1.1: `dfu-util -D firmware.bin`), for a `usb_gadget`. C++20 only.
 *
 * @code
 * // The program: beside what it does otherwise, it can be told to take firmware.
 * structo::usb::usb_dfu_runtime_function detach;
 * (void)gadget.add(detach);
 * co_await detach.wanted();                                     // then restart in DFU mode
 *
 * // The boot loader, or the program in DFU mode: a gadget with this function only.
 * structo::usb::usb_dfu_function dfu(target);                   // `target` as reloco/dfu.hpp shows
 * reloco::array<std::uint8_t, 1024> descriptors;                // pieces of the firmware come in here, too
 * structo::usb::usb_gadget gadget(udc_ref, id, descriptors.as_span());
 * (void)gadget.add(dfu);
 * co_await dfu.finished();                                      // the firmware is there, and the target took it
 * @endcode
 *
 * - After `wanted` and `finished`, let the gadget run for some 10 ms more, so that the host gets its answer.
 * - `dfu_options::transfer_size` must not be larger than the gadget's buffer: the host sends pieces of that size.
 * - The target's `write` and `finish` run in the gadget's task, and nothing else does meanwhile.
 * - Whoever has the USB port can send anything: the target has to check the firmware before it is started.
 */

#include "gadget.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/cell.hpp>
#include <reloco/dfu.hpp>

#include <utility>

namespace structo::usb {

namespace detail {
inline reloco::result<void> describe_dfu(descriptor_writer &w, const reloco::dfu_options &options,
                                         std::uint8_t protocol) noexcept {
  w.interface(usb_class::application_specific, 1, protocol);
  const auto functional = reloco::dfu_functional_descriptor(options);
  w.raw(functional.as_span());
  return w.status();
}
} // namespace detail

/** @brief The device in DFU mode. */
template <typename Target> class RELOCO_POINTER usb_dfu_function {
public:
  explicit usb_dfu_function(Target &target RELOCO_LIFETIMEBOUND, const reloco::dfu_options &options = {}) noexcept
      : dfu_(std::in_place, target, options) {}
  usb_dfu_function(const usb_dfu_function &) = delete;
  usb_dfu_function &operator=(const usb_dfu_function &) = delete;

  /** @brief How many bytes of the firmware have come. */
  [[nodiscard]] std::size_t received() const noexcept { return received_.get(); }
  /** @brief Whether the whole firmware is there, and the target took it. */
  [[nodiscard]] bool done() const noexcept { return done_.get(); }
  /** @brief Waits for that. */
  [[nodiscard]] reloco::local_task<void> finished() const noexcept {
    while (!done_.get())
      co_await kick_.wait();
  }

  // ---- a function of a usb_gadget ----

  reloco::result<void> describe(descriptor_writer &w) const noexcept {
    const auto dfu = dfu_.try_borrow();
    if (!dfu)
      return reloco::unexpected(dfu.error());
    return detail::describe_dfu(w, (*dfu)->options(), 2);
  }
  void enable(const hw::usb_device_controller_ref &, const function_pipes &) const noexcept {}
  void disable() const noexcept {
    if (auto dfu = dfu_.try_borrow_mut())
      (*dfu)->bus_reset();
  }
  reloco::result<std::size_t> control(const hw::usb_setup_packet &s, reloco::span<std::uint8_t> data) const noexcept {
    // An answer that is shorter than the host asked for would be the end of the firmware.
    const bool upload = s.request == static_cast<std::uint8_t>(reloco::dfu_request::upload);
    if (s.device_to_host() != is_read(s.request) || (upload && data.size() < s.length))
      return reloco::unexpected(reloco::error::invalid_argument);
    auto dfu = dfu_.try_borrow_mut();
    if (!dfu)
      return reloco::unexpected(dfu.error());
    const auto r = (*dfu)->control(s.request, s.value, data.as_writable_bytes());
    received_.set((*dfu)->received());
    if ((*dfu)->completed() != 0 && !done_.get()) {
      done_.set(true);
      kick_.notify();
    }
    return r;
  }

private:
  [[nodiscard]] static bool is_read(std::uint8_t request) noexcept {
    const auto r = static_cast<reloco::dfu_request>(request);
    return r == reloco::dfu_request::upload || r == reloco::dfu_request::get_status ||
           r == reloco::dfu_request::get_state;
  }

  reloco::ref_cell<reloco::dfu_device<Target>> dfu_;
  reloco::cell<std::size_t> received_{0};
  reloco::cell<bool> done_{false};
  event kick_;
};

/** @brief The interface before DFU mode, beside the device's other functions: it only takes the request to change. */
class usb_dfu_runtime_function {
public:
  explicit usb_dfu_runtime_function(const reloco::dfu_options &options = {}) noexcept : options_(options) {}
  usb_dfu_runtime_function(const usb_dfu_runtime_function &) = delete;
  usb_dfu_runtime_function &operator=(const usb_dfu_runtime_function &) = delete;

  /** @brief Waits until the host wants to send firmware. */
  [[nodiscard]] reloco::local_task<void> wanted() const noexcept {
    while (!is_wanted())
      co_await kick_.wait();
  }
  [[nodiscard]] bool is_wanted() const noexcept { return dfu_.get().detach_wanted(); }

  // ---- a function of a usb_gadget ----

  reloco::result<void> describe(descriptor_writer &w) const noexcept { return detail::describe_dfu(w, options_, 1); }
  void enable(const hw::usb_device_controller_ref &, const function_pipes &) const noexcept {}
  void disable() const noexcept {}
  reloco::result<std::size_t> control(const hw::usb_setup_packet &s, reloco::span<std::uint8_t> data) const noexcept {
    if (s.device_to_host() == (s.request == static_cast<std::uint8_t>(reloco::dfu_request::detach)))
      return reloco::unexpected(reloco::error::invalid_argument);
    reloco::dfu_runtime dfu = dfu_.get();
    const auto r = dfu.control(s.request, data.as_writable_bytes());
    dfu_.set(dfu);
    if (dfu.detach_wanted())
      kick_.notify();
    return r;
  }

private:
  reloco::dfu_options options_;
  reloco::cell<reloco::dfu_runtime> dfu_{};
  event kick_;
};

} // namespace structo::usb

#endif // RELOCO_HAS_COROUTINES
