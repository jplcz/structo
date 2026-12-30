// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// A USB device that says whatever it likes: it is enumerated, and then each driver tries to work with it.
//
// Input: one byte that picks the driver, then what the device answers, one transfer after the other: a byte with the
// status and one with the size (0xFF: as much as is asked for), then the data. When the input is used up the device is
// gone. For one choice the input is a report descriptor, with the reports behind it.
// Checks beyond "no crash": every task ends once the device is gone.

#include "fuzz_common.hpp"

#include <structo/hw/hid_report.hpp>
#include <structo/usb/cdc_acm.hpp>
#include <structo/usb/cdc_ecm.hpp>
#include <structo/usb/hid.hpp>
#include <structo/usb/mass_storage.hpp>
#include <structo/usb/usb_defs.hpp>
#include <structo/usb/usb_host.hpp>

#include <vector>

namespace {

using namespace structo;
using namespace structo::hw;
using reloco::span;
using structo_fuzz::check;

struct liar {
  structo_fuzz::input in;
  int transfers = 0;

  void answer(usb_transfer &t) noexcept {
    if (in.empty() || ++transfers > 2000) {
      t.complete(usb_status::disconnected, 0);
      return;
    }
    const std::uint8_t how = in.byte();
    if (how >= 0xF0) {
      t.complete(how < 0xF8 ? usb_status::stall : usb_status::timeout, 0);
      return;
    }
    if (!t.is_in()) {
      t.complete(usb_status::ok, t.buffer.size());
      return;
    }
    const std::uint8_t size = in.byte();
    std::size_t n = size == 0xFF ? t.buffer.size() : size;
    n = n < t.buffer.size() ? n : t.buffer.size();
    const auto part = structo_fuzz::octets(in.take(n));
    t.buffer.first(part.size()).copy_from(part);
    t.complete(usb_status::ok, part.size());
  }
};

} // namespace

template <> struct structo::hw::usb_host_traits<liar> {
  static unsigned port_count(liar &) noexcept { return 1; }
  static reloco::result<usb_port_status> port_status(liar &, unsigned) noexcept {
    usb_port_status s;
    s.connected = s.enabled = true;
    s.speed = usb_speed::high;
    return s;
  }
  static reloco::local_task<void> reset_port(liar &, unsigned) noexcept { co_return; }
  static reloco::result<void> submit(liar &h, usb_transfer &t) noexcept {
    h.answer(t);
    return {};
  }
  static void cancel(liar &, usb_transfer &) noexcept {}
  static void reset_data_toggle(liar &, const usb_pipe &) noexcept {}
  static reloco::result<void> configure_hub(liar &, const usb_pipe &, const usb_hub_info &) noexcept { return {}; }
  static void forget_device(liar &, const usb_route &) noexcept {}
};

namespace {

/** Transfers complete at once, so a task runs to its end. */
template <typename T> bool finish(reloco::local_task<T> t) {
  t.resume();
  check(t.done(), "a task ends when every transfer has");
  return t.take().has_value();
}

void decode_reports(structo_fuzz::input &in) {
  hid_decoder<> d;
  if (!d.parse(structo_fuzz::octets(in.sized())))
    return;
  (void)d.capabilities();
  (void)d.max_input_size();
  (void)d.abs_info(input_axis::x);
  std::size_t events = 0;
  const auto count = [&events](const input_event &) noexcept { ++events; };
  while (!in.empty())
    d.decode(structo_fuzz::octets(in.sized()), count);
  d.release_all(count);
  reloco::array<std::uint8_t, 8> leds{};
  if (const auto n = d.led_report(7, leds.as_span()))
    check(*n <= leds.size(), "a report fits its buffer");
}

void drive_hid(const usb::usb_device &dev) {
  const usb::usb_hid<32> hid;
  reloco::array<std::uint8_t, 256> scratch{};
  if (!finish(hid.attach(dev, scratch.as_span())))
    return;
  auto task = hid.run();
  task.resume();
  // It waits for its reader when the queue is full.
  for (int i = 0; i < 100'000 && !task.done(); ++i)
    (void)hid.try_read_event();
  check(task.done(), "the reader's task ends with the device");
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  const std::uint8_t pick = in.byte();
  if (pick % 6 == 5) {
    decode_reports(in);
    return;
  }
  liar device{in};
  const usb_host_controller_ref port(device);
  const usb::usb_host host(port);
  std::vector<std::uint8_t> config(256);
  const usb::usb_device dev(port, span<std::uint8_t>(config));
  if (!finish(host.enumerate(0, dev)))
    return;
  const usb::config_view cfg = dev.config();
  for (unsigned nth = 0; nth < 4; ++nth)
    if (const auto itf = cfg.find_interface(usb::any, usb::any, usb::any, usb::any, nth)) {
      check(itf->begin <= itf->end && itf->end <= cfg.bytes().size(), "an interface lies in its configuration");
      (void)cfg.find_descriptor(*itf, usb::descriptor_type::hid);
      (void)cfg.find_cs_descriptor(*itf, 15);
    }
  reloco::array<char, 40> name{};
  (void)finish(dev.get_string(2, name.as_span()));

  switch (pick % 6) {
  case 0:
    drive_hid(dev);
    break;
  case 1: {
    usb::mass_storage disk;
    if (!finish(disk.attach(dev)))
      break;
    std::vector<std::uint8_t> room(std::size_t{4} * 4096);
    if (disk.block_size() != 0 && disk.block_size() <= room.size())
      (void)finish(disk.read_blocks(0, span<std::uint8_t>(room).first(disk.block_size())));
    (void)finish(disk.flush());
    break;
  }
  case 2: {
    usb::cdc_ecm net;
    if (!finish(net.attach(dev)))
      break;
    reloco::array<std::uint8_t, 1514> frame{};
    for (int i = 0; i < 20; ++i)
      if (!finish(net.receive(frame.as_span())))
        break;
    break;
  }
  case 3: {
    usb::cdc_acm<256, 256> serial;
    (void)finish(serial.attach(dev));
    break;
  }
  default:
    (void)finish(dev.clear_halt(usb_pipe{}));
    break;
  }
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
