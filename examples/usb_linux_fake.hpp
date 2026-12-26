// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// Shared by the Linux USB demos: a fake USB host controller with one root port and two simulated
// devices whose "wire" side is a Linux file descriptor:
//
//   ecm_device  CDC-ECM Ethernet adapter. Frames the board sends become frames written to a TAP
//               interface; frames read from the TAP are delivered to the board.
//   acm_device  CDC-ACM serial port. Bytes the board sends are written to a pty master; bytes typed
//               into the pty slave (minicom, screen, pppd ...) are delivered to the board.
//
// A real controller driver implements the same hooks (usb_host_traits) on its transfer descriptors and
// completes them from an interrupt; here `hcd::pump()` plays that role and is called once per
// scheduler round. For controlled test/CI/development setups only.

#include <reloco/span.hpp>
#include <structo/hw/usb_host_controller_ref.hpp>
#include <structo/usb/usb_defs.hpp>

#if RELOCO_HAS_COROUTINES

#include "posix_console.hpp"

#include <algorithm>
#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <structo/hw/usb_hcd_env.hpp>

namespace usbfake {

using namespace structo;
using demo::now_ms;

struct reply {
  bool nak = false;
  hw::usb_status status = hw::usb_status::ok;
  std::size_t actual = 0;
};

// A simulated device: standard control requests (descriptors, address, configuration ...) are handled
// here, subclasses add their class requests and bulk endpoints.
class device {
public:
  virtual ~device() = default;

  // Called when the device is (re)plugged: it starts unaddressed and unconfigured again.
  void on_plug() noexcept {
    address_ = 0;
    config_ = 0;
  }

  [[nodiscard]] reply process(hw::usb_transfer &t) {
    return t.pipe.type == hw::usb_transfer_type::control ? control(t) : bulk(t);
  }

protected:
  device(std::uint16_t vid, std::uint16_t pid) noexcept {
    dev_desc_ = {{18, 1, 0x00, 0x02, 0, 0, 0, 64, static_cast<std::uint8_t>(vid), static_cast<std::uint8_t>(vid >> 8),
                  static_cast<std::uint8_t>(pid), static_cast<std::uint8_t>(pid >> 8), 0x00, 0x01, 1, 2, 3, 1}};

    set_string(1, "structo");
    set_string(3, "0001");
  }

  // Strings are stored as UTF-16LE string descriptors (ASCII only here).
  void set_string(std::size_t index, reloco::string_view ascii) noexcept {
    auto &s = strings_[index];
    std::size_t n = 2;
    for (const char c : ascii) {
      if (n + 2 > s.size())
        break;
      s[n++] = static_cast<std::uint8_t>(c);
      s[n++] = 0;
    }
    s[0] = static_cast<std::uint8_t>(n);
    s[1] = 3;
  }

  template <typename... Bytes> void add_config(Bytes... bytes) noexcept {
    ((cfg_[cfg_len_++] = static_cast<std::uint8_t>(bytes)), ...);
    cfg_[2] = static_cast<std::uint8_t>(cfg_len_); // wTotalLength
  }

  void begin_config(std::uint8_t interfaces) noexcept {
    cfg_len_ = 0;
    add_config(9, 2, 0, 0, interfaces, 1, 0, 0x80, 50);
  }

  virtual reply class_request(hw::usb_transfer &) { return {false, hw::usb_status::stall, 0}; }
  virtual reply bulk(hw::usb_transfer &) { return {false, hw::usb_status::stall, 0}; }

private:
  reply control(hw::usb_transfer &t) {
    const hw::usb_setup_packet &s = t.setup;
    const reloco::span<std::uint8_t> buf = t.buffer;
    auto send = [&](reloco::span<const std::uint8_t> src) {
      std::size_t n = src.size() < s.length ? src.size() : s.length;
      n = n < t.buffer.size() ? n : t.buffer.size();
      std::copy_n(src.begin(), n, buf.begin());
      return reply{false, hw::usb_status::ok, n};
    };
    if (s.request_type == 0x80 && s.request == usb::request::get_descriptor) {
      const std::uint8_t type = static_cast<std::uint8_t>(s.value >> 8);
      const std::uint8_t idx = static_cast<std::uint8_t>(s.value);
      if (type == usb::descriptor_type::device)
        return send(dev_desc_);
      if (type == usb::descriptor_type::configuration)
        return send(reloco::span<const std::uint8_t>{cfg_}.first(cfg_len_));
      if (type == usb::descriptor_type::string && idx < 6 && strings_[idx][0] != 0)
        return send(reloco::span<const std::uint8_t>{strings_[idx]}.first(strings_[idx][0]));
      return {false, hw::usb_status::stall, 0};
    }
    if (s.request_type == 0x00 && s.request == usb::request::set_address) {
      address_ = static_cast<std::uint8_t>(s.value);
      return {};
    }
    if (s.request_type == 0x00 && s.request == usb::request::set_configuration) {
      config_ = static_cast<std::uint8_t>(s.value);
      return {};
    }
    if ((s.request_type == 0x01 && s.request == usb::request::set_interface) ||
        (s.request_type == 0x02 && s.request == usb::request::clear_feature))
      return {};
    return class_request(t);
  }

  reloco::array<std::uint8_t, 18> dev_desc_{};
  reloco::array<std::uint8_t, 128> cfg_{};
  std::size_t cfg_len_ = 0;
  reloco::array<reloco::array<std::uint8_t, 40>, 6> strings_{}; // by string index; [0] == 0 means "not present"
  std::uint8_t address_ = 0;
  std::uint8_t config_ = 0;
};

// CDC-ECM adapter whose Ethernet side is a TAP fd. `mac_hex` is the iMACAddress string: 12 hex digits.
class ecm_device final : public device {
public:
  using frame_log_fn = void (*)(reloco::string_view dir, reloco::span<const std::uint8_t> frame);

  ecm_device(reloco::c_fd tap RELOCO_LIFETIMEBOUND, reloco::string_view mac_hex, frame_log_fn log = nullptr) noexcept
      : device(0x1d6b, 0x0102), fd_(tap), log_(log) {
    set_string(2, "structo fake USB Ethernet");
    set_string(4, mac_hex);
    begin_config(2);
    add_config(9, 4, 0, 0, 1, 2, 6, 0, 0);                          // comm interface, ECM
    add_config(13, 0x24, 0x0F, 4, 0, 0, 0, 0, 0xDC, 0x05, 0, 0, 0); // Ethernet descriptor: MAC string 4, MTU 1500
    add_config(7, 5, 0x81, 3, 16, 0, 16);                           // notification endpoint
    add_config(9, 4, 1, 0, 0, 0x0A, 0, 0, 0);                       // data interface, alt 0: no endpoints
    add_config(9, 4, 1, 1, 2, 0x0A, 0, 0, 0);                       // data interface, alt 1: bulk pair
    add_config(7, 5, 0x02, 2, 64, 0, 0);                            // bulk OUT (host -> device)
    add_config(7, 5, 0x83, 2, 64, 0, 0);                            // bulk IN (device -> host)
  }

private:
  reply class_request(hw::usb_transfer &t) override {
    if (t.setup.request == 0x43) // SET_ETHERNET_PACKET_FILTER
      return {};
    return {false, hw::usb_status::stall, 0};
  }

  // OUT: the board sends one frame -> write it to the TAP. IN: a frame from the TAP -> the board.
  reply bulk(hw::usb_transfer &t) override {
    const reloco::span<std::uint8_t> buf = t.buffer;
    if (t.pipe.endpoint == 2 && !t.is_in()) {
      if (log_)
        log_("tx", buf);
      (void)fd_.write(buf.as_bytes()); // a TAP write is one whole frame
      return {false, hw::usb_status::ok, t.buffer.size()};
    }
    if (t.pipe.endpoint == 3 && t.is_in()) {
      const auto n = fd_.read(buf.as_writable_bytes());
      if (!n || *n == 0)
        return {true, hw::usb_status::ok, 0}; // nothing waiting (EAGAIN): NAK
      if (log_)
        log_("rx", buf.first(*n));
      return {false, hw::usb_status::ok, *n};
    }
    return {false, hw::usb_status::stall, 0};
  }

  reloco::c_fd fd_;
  frame_log_fn log_;
};

// CDC-ACM serial port whose UART side is a pty master fd.
class acm_device final : public device {
public:
  explicit acm_device(reloco::c_fd pty RELOCO_LIFETIMEBOUND) noexcept : device(0x1d6b, 0x0104), fd_(pty) {
    set_string(2, "structo fake USB Serial");
    begin_config(2);
    add_config(9, 4, 0, 0, 1, 2, 2, 1, 0);    // comm interface, ACM
    add_config(5, 0x24, 0, 0x10, 0x01);       // CDC header functional descriptor
    add_config(7, 5, 0x83, 3, 8, 0, 16);      // notification endpoint
    add_config(9, 4, 1, 0, 2, 0x0A, 0, 0, 0); // data interface
    add_config(7, 5, 0x01, 2, 64, 0, 0);      // bulk OUT (host -> device)
    add_config(7, 5, 0x82, 2, 64, 0, 0);      // bulk IN (device -> host)
  }

private:
  reply class_request(hw::usb_transfer &t) override {
    if (t.setup.request == 0x20) // SET_LINE_CODING: data stage already carries the 7 bytes
      return {false, hw::usb_status::ok, t.buffer.size()};
    if (t.setup.request == 0x22) // SET_CONTROL_LINE_STATE (DTR/RTS)
      return {};
    return {false, hw::usb_status::stall, 0};
  }

  // OUT: serial bytes from the board -> pty (dropped while nobody has the slave open).
  // IN: bytes typed on the pty -> the board.
  reply bulk(hw::usb_transfer &t) override {
    const reloco::span<std::uint8_t> buf = t.buffer;
    if (t.pipe.endpoint == 1 && !t.is_in()) {
      (void)fd_.write_all(buf.as_bytes()); // fails (EIO) while nobody has the slave open: dropped
      return {false, hw::usb_status::ok, t.buffer.size()};
    }
    if (t.pipe.endpoint == 2 && t.is_in()) {
      const auto n = fd_.read(buf.as_writable_bytes());
      if (!n || *n == 0)
        return {true, hw::usb_status::ok, 0};
      return {false, hw::usb_status::ok, *n};
    }
    return {false, hw::usb_status::stall, 0};
  }

  reloco::c_fd fd_;
};

// Fake host controller: one root port, one pluggable device. Transfers queue up and are completed by pump().
class hcd {
public:
  static constexpr std::size_t slots = 8;

  void plug(device &d RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    d.on_plug(); // before it is lent to the controller (Rust: `d` is moved into `self.dev`)
    dev_ = d;
    reset_done_ = false;
    changed_ = true;
  }
  void unplug() noexcept {
    dev_.reset();
    reset_done_ = false;
    changed_ = true;
  }
  [[nodiscard]] bool plugged() const noexcept { return dev_.has_value(); }

  // The "interrupt handler": completes what the device can answer now. NAKed transfers stay queued.
  void pump() noexcept {
    for (hw::registered_transfer &slot : pending_) {
      if (!dev_)
        return;
      if (!slot.busy())
        continue;
      const reply r = (*dev_).process(slot.transfer());
      if (r.nak)
        continue;
      // Out of the slot first: completing may resume a coroutine that submits again.
      slot.take().complete(r.status, r.actual);
    }
  }

  reloco::optional<device &> dev_;
  bool reset_done_ = false;
  bool changed_ = false;
  reloco::array<hw::registered_transfer, slots> pending_{};
};

} // namespace usbfake

template <> struct structo::hw::usb_host_traits<usbfake::hcd> {
  static unsigned port_count(usbfake::hcd &) noexcept { return 1; }
  static reloco::result<usb_port_status> port_status(usbfake::hcd &h, unsigned) noexcept {
    usb_port_status s;
    s.connected = h.dev_.has_value();
    s.enabled = h.reset_done_;
    s.speed = usb_speed::high;
    s.changed = h.changed_;
    h.changed_ = false; // reading clears the change flag
    return s;
  }
  static reloco::local_task<void> reset_port(usbfake::hcd &h, unsigned) noexcept {
    h.reset_done_ = true;
    co_return;
  }
  static reloco::result<void> submit(usbfake::hcd &h, usb_transfer &t RELOCO_LIFETIME_CAPTURE_BY(h)) noexcept {
    if (!h.dev_)
      return reloco::unexpected(reloco::error::not_found);
    for (hw::registered_transfer &slot : h.pending_)
      if (!slot.busy()) {
        slot.bind(t);
        return {};
      }
    return reloco::unexpected(reloco::error::busy);
  }
  static void cancel(usbfake::hcd &h, usb_transfer &t) noexcept {
    for (hw::registered_transfer &slot : h.pending_)
      if (slot.holds(t))
        slot.clear();
  }
  static void reset_data_toggle(usbfake::hcd &, const usb_pipe &) noexcept {}
};

#endif // RELOCO_HAS_COROUTINES
