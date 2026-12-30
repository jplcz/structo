// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "bootldr_test_reactor.hpp"
#include "test_cell.hpp"
#include <reloco/cell.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <structo/bootldr/usb_stack.hpp>
#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/net_device_ref.hpp>
#include <structo/hw/uart_ref.hpp>
#include <structo/usb/cdc_acm.hpp>
#include <structo/usb/cdc_ecm.hpp>
#include <structo/usb/hid.hpp>
#include <structo/usb/mass_storage.hpp>
#include <structo/usb/usb_host.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/vec_deque.hpp>

#include "net_test_support.hpp"

using namespace structo;
using namespace structo::hw;
using net_test::append;
using net_test::bytes;
using net_test::make_bytes;
using net_test::push;

namespace {

// The data stage buffer of a transfer as a span.
reloco::span<std::uint8_t> xfer_buf(const usb_transfer &t) noexcept { return t.buffer; }

struct reply {
  bool nak = false; // device has nothing yet: the controller keeps polling
  usb_status status = usb_status::ok;
  std::size_t actual = 0;
};

// A simulated USB device: standard control requests are handled here, classes override bulk/class requests.
struct RELOCO_OWNER sim_device {
  bytes dev_desc;
  bytes cfg_desc;
  reloco::array<bytes, 8> strings; // string descriptors by index (UTF-16, header included)
  std::uint8_t address = 0;
  std::uint8_t config = 0;
  unsigned set_interface_count = 0;
  std::uint16_t last_alt = 0;
  unsigned clear_halt_count = 0;
  std::uint8_t max_packet0 = 64;

  virtual ~sim_device() = default;

  void make_device_descriptor() {
    dev_desc = make_bytes({18, 1, 0x00, 0x02, 0, 0, 0, max_packet0, 0x34, 0x12, 0x78, 0x56, 0x00, 0x01, 1, 2, 3, 1});
  }

  void set_string(std::size_t index, reloco::string_view ascii) {
    bytes b;
    push(b, 0);
    push(b, 3);
    for (const char c : ascii) {
      push(b, static_cast<std::uint8_t>(c));
      push(b, 0);
    }
    b[0] = static_cast<std::uint8_t>(b.size());
    strings[index] = std::move(b);
  }

  // Fixes up wTotalLength after the config body was assembled.
  void finish_config() {
    cfg_desc[2] = static_cast<std::uint8_t>(cfg_desc.size());
    cfg_desc[3] = static_cast<std::uint8_t>(cfg_desc.size() >> 8);
  }

  static void put_config_header(bytes &b, std::uint8_t interfaces) {
    const bytes h = make_bytes({9, 2, 0, 0, interfaces, 1, 0, 0x80, 50});
    append(b, net_test::as_span(h));
  }

  reply control(usb_transfer &t) {
    const usb_setup_packet &s = t.setup;
    const auto buf = xfer_buf(t);
    auto send = [&](const bytes &src) {
      const std::size_t n = src.size() < s.length ? src.size() : s.length;
      const std::size_t m = n < t.buffer.size() ? n : t.buffer.size();
      for (std::size_t i = 0; i < m; ++i)
        buf[i] = src[i];
      return reply{false, usb_status::ok, m};
    };
    if (s.request_type == 0x80 && s.request == usb::request::get_descriptor) {
      const std::uint8_t type = static_cast<std::uint8_t>(s.value >> 8);
      const std::uint8_t idx = static_cast<std::uint8_t>(s.value);
      if (type == usb::descriptor_type::device)
        return send(dev_desc);
      if (type == usb::descriptor_type::configuration)
        return send(cfg_desc);
      if (type == usb::descriptor_type::string && idx < 8 && !strings[idx].empty())
        return send(strings[idx]);
      return {false, usb_status::stall, 0};
    }
    if (s.request_type == 0x00 && s.request == usb::request::set_address) {
      address = static_cast<std::uint8_t>(s.value);
      return {};
    }
    if (s.request_type == 0x00 && s.request == usb::request::set_configuration) {
      config = static_cast<std::uint8_t>(s.value);
      return {};
    }
    if (s.request_type == 0x01 && s.request == usb::request::set_interface) {
      ++set_interface_count;
      last_alt = s.value;
      return {};
    }
    if (s.request_type == 0x02 && s.request == usb::request::clear_feature) {
      ++clear_halt_count;
      return {};
    }
    return class_request(t);
  }

  /** The device that answers to @p a: this one, or one behind it. */
  virtual reloco::optional<sim_device &> find(std::uint8_t a) & RELOCO_LIFETIMEBOUND {
    if (a == address)
      return *this;
    return reloco::nullopt;
  }

  virtual reply class_request(usb_transfer &) { return {false, usb_status::stall, 0}; }
  virtual reply bulk(usb_transfer &) { return {false, usb_status::stall, 0}; }
};

// Fake host controller: runs transfers against one simulated device. Completes inline, or on pump() when
// `defer` is set; NAKed transfers stay queued and are re-polled on pump().
struct fake_hcd {
  reloco::optional<sim_device &> dev{};
  bool defer = false;
  bool reset_done = false;
  bool changed = false; // port change flag, cleared by port_status()
  unsigned resets = 0;
  unsigned cancels = 0;
  unsigned toggle_resets = 0;
  usb_hub_info last_hub{};
  unsigned hubs = 0;
  usb_route last_forgotten{};
  static constexpr std::size_t slots = 8;
  reloco::array<reloco::optional<usb_transfer &>, slots> pending{};
  reloco::array<reply, slots> stored{};
  reloco::array<bool, slots> has_reply{};

  // Connects @p d until unplug() or the end of the test: nothing runs the controller after that.
  void plug(sim_device &d) noexcept {
    RELOCO_UNSAFE("the tests stop driving the controller before the device goes") { dev = test_pin(d); }
  }
  void unplug() noexcept { dev.reset(); }

  reply process(usb_transfer &t) {
    if (!dev) // unplugged: transfers hang until the stack cancels them
      return {true, usb_status::ok, 0};
    const auto to = dev->find(t.pipe.address);
    if (!to)
      return {false, usb_status::timeout, 0};
    return t.pipe.type == usb_transfer_type::control ? to->control(t) : to->bulk(t);
  }

  void pump() {
    for (std::size_t i = 0; i < slots; ++i) {
      if (!pending[i])
        continue;
      usb_transfer &t = *pending[i];
      if (!has_reply[i])
        stored[i] = process(t);
      if (stored[i].nak) {
        has_reply[i] = false;
        continue;
      }
      pending[i].reset();
      const reply r = stored[i];
      t.complete(r.status, r.actual);
    }
  }

  std::size_t pending_count() const {
    std::size_t n = 0;
    for (const auto &p : pending)
      n += p.has_value();
    return n;
  }
};

} // namespace

template <> struct structo::hw::usb_host_traits<fake_hcd> {
  static unsigned port_count(fake_hcd &) noexcept { return 1; }
  static reloco::result<usb_port_status> port_status(fake_hcd &h, unsigned) noexcept {
    usb_port_status s;
    s.connected = h.dev.has_value();
    s.enabled = h.reset_done;
    s.speed = usb_speed::high;
    s.changed = h.changed;
    h.changed = false;
    return s;
  }
  static reloco::local_task<void> reset_port(fake_hcd &h, unsigned) noexcept {
    h.reset_done = true;
    ++h.resets;
    co_return;
  }
  static reloco::result<void> submit(fake_hcd &h, usb_transfer &t) noexcept {
    if (!h.dev)
      return reloco::unexpected(reloco::error::not_found);
    const reply r = h.process(t);
    if (!h.defer && !r.nak) {
      t.complete(r.status, r.actual);
      return {};
    }
    for (std::size_t i = 0; i < fake_hcd::slots; ++i)
      if (!h.pending[i]) {
        RELOCO_UNSAFE("a transfer is cancelled, which unlinks it, or completed before it is destroyed") {
          h.pending[i] = test_pin(t);
        }
        h.stored[i] = r;
        h.has_reply[i] = !r.nak;
        return {};
      }
    return reloco::unexpected(reloco::error::busy);
  }
  static void cancel(fake_hcd &h, usb_transfer &t) noexcept {
    for (auto &p : h.pending)
      if (p && &*p == &t) {
        p.reset();
        ++h.cancels;
      }
  }
  static void reset_data_toggle(fake_hcd &h, const usb_pipe &) noexcept { ++h.toggle_resets; }
  static reloco::result<void> configure_hub(fake_hcd &h, const usb_pipe &, const usb_hub_info &hub) noexcept {
    h.last_hub = hub;
    ++h.hubs;
    return {};
  }
  static void forget_device(fake_hcd &h, const usb_route &r) noexcept { h.last_forgotten = r; }
};

namespace {

// Drives a top-level task to completion, pumping the controller between resumes.
template <typename T> reloco::result<T> run(const test_cell<fake_hcd> &h, reloco::local_task<T> t) {
  t.resume();
  for (int i = 0; i < 1000 && !t.done(); ++i)
    h->pump();
  EXPECT_TRUE(t.done());
  return t.take();
}

// ---------------------------------------------------------------------------------------------
// CDC-ACM device
// ---------------------------------------------------------------------------------------------

struct acm_device : sim_device {
  bytes received;                   // bytes the host sent on the bulk OUT endpoint
  reloco::vec_deque<bytes> to_host; // packets queued for the bulk IN endpoint
  bytes line_coding;
  std::uint16_t control_line_state = 0;

  acm_device() {
    make_device_descriptor();
    put_config_header(cfg_desc, 2);
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 0, 0, 1, 2, 2, 1, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({5, 0x24, 0, 0x10, 0x01})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x83, 3, 8, 0, 16})));
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 1, 0, 2, 0x0A, 0, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x01, 2, 64, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x82, 2, 64, 0, 0})));
    finish_config();
  }

  reply class_request(usb_transfer &t) override {
    const auto buf = xfer_buf(t);
    if (t.setup.request == 0x20) {
      line_coding = make_bytes(buf);
      return {false, usb_status::ok, t.buffer.size()};
    }
    if (t.setup.request == 0x22) {
      control_line_state = t.setup.value;
      return {};
    }
    return {false, usb_status::stall, 0};
  }

  reply bulk(usb_transfer &t) override {
    const auto buf = xfer_buf(t);
    if (t.pipe.endpoint == 1 && !t.is_in()) {
      append(received, buf);
      return {false, usb_status::ok, t.buffer.size()};
    }
    if (t.pipe.endpoint == 2 && t.is_in()) {
      if (to_host.empty())
        return {true, usb_status::ok, 0};
      const bytes p = reloco::take(to_host[0]);
      (void)to_host.try_pop_front();
      const std::size_t n = p.size() < t.buffer.size() ? p.size() : t.buffer.size();
      for (std::size_t i = 0; i < n; ++i)
        buf[i] = p[i];
      return {false, usb_status::ok, n};
    }
    return {false, usb_status::stall, 0};
  }
};

struct fixture {
  const test_cell<fake_hcd> hcd{};
  const usb_host_controller_ref ref{*hcd};
  const test_cell<usb::usb_host> host{ref};
  const test_cell<reloco::array<std::uint8_t, 512>> cfg{};
  const test_cell<usb::usb_device> dev{ref, reloco::span<std::uint8_t>(*cfg)};

  bool enumerate(sim_device &d) const {
    hcd->plug(d);
    return run(hcd, host->enumerate(0, *dev)).has_value();
  }
};

} // namespace

TEST(UsbHost, EnumerateAssignsAddressAndConfigures) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  EXPECT_EQ(d.address, 1);
  EXPECT_EQ(d.config, 1);
  EXPECT_TRUE(f.dev->configured());
  EXPECT_EQ(f.dev->address(), 1);
  EXPECT_EQ(f.dev->descriptor().vendor_id, 0x1234);
  EXPECT_EQ(f.dev->descriptor().product_id, 0x5678);
  EXPECT_EQ(f.dev->descriptor().max_packet0, 64);
  EXPECT_EQ(f.hcd->resets, 1u);
  EXPECT_EQ(f.dev->speed(), usb_speed::high);
  EXPECT_TRUE(f.dev->config().valid());
  EXPECT_EQ(f.dev->config().total_length(), d.cfg_desc.size());
}

TEST(UsbHost, EnumerateNothingConnected) {
  const fixture f;
  auto r = run(f.hcd, f.host->enumerate(0, *f.dev));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::not_found);
}

TEST(UsbHost, EnumerateBadPort) {
  const fixture f;
  acm_device d;
  f.hcd->plug(d);
  auto r = run(f.hcd, f.host->enumerate(5, *f.dev));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::invalid_argument);
}

TEST(UsbHost, ConfigTooLargeForStorage) {
  const fixture f;
  acm_device d;
  reloco::array<std::uint8_t, 16> tiny{};
  usb::usb_device small{f.ref, reloco::span<std::uint8_t>(tiny)};
  f.hcd->plug(d);
  auto r = run(f.hcd, f.host->enumerate(0, small));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::capacity_exceeded);
}

TEST(UsbHost, ReleaseRecyclesAddress) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  EXPECT_EQ(f.dev->address(), 1);
  f.host->release(*f.dev);
  d.address = 0;
  ASSERT_TRUE(f.enumerate(d));
  EXPECT_EQ(f.dev->address(), 1);
}

TEST(UsbHost, DeferredCompletion) {
  const fixture f;
  acm_device d;
  f.hcd->defer = true;
  ASSERT_TRUE(f.enumerate(d));
  EXPECT_TRUE(f.dev->configured());
}

TEST(UsbHost, GetStringAscii) {
  const fixture f;
  acm_device d;
  d.set_string(1, "Structo");
  ASSERT_TRUE(f.enumerate(d));
  reloco::array<char, 16> out{};
  auto r = run(f.hcd, f.dev->get_string(1, reloco::span<char>(out)));
  ASSERT_TRUE(r.has_value());
  ASSERT_EQ(*r, 7u);
  EXPECT_EQ(reloco::string_view(out.as_span().first(*r)), "Structo");
}

TEST(UsbHost, TransferToGoneDeviceReportsDisconnected) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  f.hcd->unplug();
  auto r = run(f.hcd, f.dev->control({0x80, usb::request::get_status, 0, 0, 2}));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::operation_canceled);
}

TEST(UsbDefs, FindInterfaceAndEndpoints) {
  acm_device d;
  usb::config_view cv{net_test::as_span(d.cfg_desc)};
  ASSERT_TRUE(cv.valid());
  auto comm = cv.find_interface(usb::usb_class::cdc, 2);
  ASSERT_TRUE(comm.has_value());
  EXPECT_EQ(comm->number, 0);
  EXPECT_EQ(comm->endpoint_count, 1u);
  EXPECT_TRUE(comm->find_endpoint(usb_transfer_type::interrupt, usb_direction::in).has_value());
  auto cs = cv.find_cs_descriptor(*comm, 0);
  ASSERT_TRUE(cs.has_value());
  EXPECT_EQ(cs->size(), 5u);
  auto data = cv.find_interface(usb::usb_class::cdc_data);
  ASSERT_TRUE(data.has_value());
  EXPECT_EQ(data->endpoint_count, 2u);
  const auto in = data->find_endpoint(usb_transfer_type::bulk, usb_direction::in);
  ASSERT_TRUE(in.has_value());
  EXPECT_EQ(in->number(), 2);
  EXPECT_EQ(in->max_packet, 64);
  EXPECT_EQ(cv.find_interface(usb::usb_class::mass_storage).error(), reloco::error::not_found);
  EXPECT_EQ(cv.find_interface(usb::usb_class::cdc, 2, usb::any, 1).error(), reloco::error::not_found);
}

TEST(UsbDefs, MalformedDescriptorChainRejected) {
  bytes b = make_bytes({9, 2, 12, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 0, 8, 6, 0x50, 0});
  usb::config_view cv{net_test::as_span(b)};
  auto r = cv.find_interface(usb::usb_class::mass_storage);
  ASSERT_TRUE(r.has_value());
  bytes bad = make_bytes({9, 2, 12, 0, 1, 1, 0, 0x80, 50, 200, 4});
  usb::config_view bv{net_test::as_span(bad)};
  EXPECT_EQ(bv.find_interface(usb::usb_class::mass_storage).error(), reloco::error::invalid_argument);
}

// ---------------------------------------------------------------------------------------------
// CDC-ACM through uart_ref
// ---------------------------------------------------------------------------------------------

TEST(UsbCdcAcm, AttachSetsControlLinesAndLineCoding) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_acm<256, 256> acm;
  auto r = run(f.hcd, acm.attach(*f.dev));
  ASSERT_TRUE(r.has_value());
  EXPECT_TRUE(acm.attached());
  EXPECT_EQ(d.control_line_state, 3);

  auto parts = acm.split();
  auto tx = parts.tx.run();
  tx.resume();
  ASSERT_EQ(d.line_coding.size(), 7u);
  EXPECT_EQ(d.line_coding[0], 0x00); // 115200 = 0x0001C200
  EXPECT_EQ(d.line_coding[1], 0xC2);
  EXPECT_EQ(d.line_coding[2], 0x01);
  EXPECT_EQ(d.line_coding[6], 8);

  hw::uart_config cfg;
  cfg.baud_rate = 9600;
  cfg.parity = hw::uart_parity::even;
  hw::uart_ref uart{parts.port};
  ASSERT_TRUE(uart.configure(cfg).has_value());
  EXPECT_EQ(d.line_coding[0], 0x80); // 9600 = 0x2580
  EXPECT_EQ(d.line_coding[1], 0x25);
  EXPECT_EQ(d.line_coding[5], 2); // even parity
  parts.port.detach();
  EXPECT_TRUE(tx.done());
}

TEST(UsbCdcAcm, TransmitThroughUart) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_acm<256, 256> acm;
  ASSERT_TRUE(run(f.hcd, acm.attach(*f.dev)).has_value());
  auto parts = acm.split();
  auto tx = parts.tx.run();
  tx.resume();
  hw::uart_ref uart{parts.port};
  ASSERT_TRUE(uart.write_string("hello").has_value());
  const bytes expect = make_bytes({'h', 'e', 'l', 'l', 'o'});
  EXPECT_TRUE(net_test::bytes_equal(d.received, expect));
  parts.port.detach();
  EXPECT_TRUE(tx.done());
}

TEST(UsbCdcAcm, ReceiveThroughUart) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_acm<256, 256> acm;
  ASSERT_TRUE(run(f.hcd, acm.attach(*f.dev)).has_value());
  auto parts = acm.split();
  auto rx = parts.rx.run();
  rx.resume();
  EXPECT_EQ(f.hcd->pending_count(), 1u); // IN transfer waiting for data
  hw::uart_ref uart{parts.port};
  EXPECT_FALSE(parts.port.rx_ready());

  ASSERT_TRUE(d.to_host.try_push_back(make_bytes({'o', 'k', '!'})).has_value());
  f.hcd->pump();
  ASSERT_TRUE(parts.port.rx_ready());
  auto a = uart.get_byte(1);
  auto b = uart.get_byte(1);
  auto c = uart.get_byte(1);
  ASSERT_TRUE(a && b && c);
  EXPECT_EQ(*a, 'o');
  EXPECT_EQ(*b, 'k');
  EXPECT_EQ(*c, '!');
  EXPECT_FALSE(parts.port.rx_ready());
  EXPECT_EQ(f.hcd->pending_count(), 1u); // re-armed

  // Destroying the pump cancels the pending transfer at the controller.
  rx = reloco::local_task<void>{};
  EXPECT_EQ(f.hcd->cancels, 1u);
  EXPECT_EQ(f.hcd->pending_count(), 0u);
}

TEST(UsbCdcAcm, ReceiveBackpressureWhenRingFull) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_acm<64, 64> acm; // ring holds exactly one packet
  ASSERT_TRUE(run(f.hcd, acm.attach(*f.dev)).has_value());
  auto parts = acm.split();
  auto rx = parts.rx.run();
  rx.resume();
  ASSERT_TRUE(d.to_host.try_push_back(make_bytes(64, 0x55)).has_value());
  f.hcd->pump();
  EXPECT_EQ(f.hcd->pending_count(), 0u); // ring full: no new IN is issued
  EXPECT_EQ(d.to_host.size(), 0u);
  std::uint8_t b = 0;
  hw::uart_ref uart{parts.port};
  auto g = uart.get_byte(1);
  ASSERT_TRUE(g.has_value());
  b = *g;
  EXPECT_EQ(b, 0x55);
  EXPECT_EQ(f.hcd->pending_count(), 0u); // still not a whole packet free
  for (int i = 0; i < 63; ++i)
    ASSERT_TRUE(uart.get_byte(1).has_value());
  EXPECT_EQ(f.hcd->pending_count(), 1u); // drained: reading resumed
  parts.port.detach();
}

TEST(UsbCdcAcm, AttachFailsWithoutAcmFunction) {
  const fixture f;
  acm_device d;
  d.cfg_desc[10] = 0; // interface 0 no longer class 2
  d.cfg_desc[14] = 0;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_acm<> acm;
  auto r = run(f.hcd, acm.attach(*f.dev));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::not_found);
}

// ---------------------------------------------------------------------------------------------
// CDC-ECM
// ---------------------------------------------------------------------------------------------

struct ecm_device : sim_device {
  reloco::vector<bytes> sent;       // bulk OUT transfers
  reloco::vec_deque<bytes> to_host; // frames for bulk IN
  std::uint16_t packet_filter = 0;

  ecm_device() {
    make_device_descriptor();
    set_string(4, "02aabbccdd01");
    put_config_header(cfg_desc, 2);
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 0, 0, 1, 2, 6, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({13, 0x24, 0x0F, 4, 0, 0, 0, 0, 0xDC, 0x05, 0, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x81, 3, 16, 0, 16})));
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 1, 0, 0, 0x0A, 0, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 1, 1, 2, 0x0A, 0, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x02, 2, 64, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x83, 2, 64, 0, 0})));
    finish_config();
  }

  reply class_request(usb_transfer &t) override {
    if (t.setup.request == 0x43) {
      packet_filter = t.setup.value;
      return {};
    }
    return {false, usb_status::stall, 0};
  }

  reply bulk(usb_transfer &t) override {
    const auto buf = xfer_buf(t);
    if (t.pipe.endpoint == 2 && !t.is_in()) {
      (void)sent.try_push_back(make_bytes(buf));
      return {false, usb_status::ok, t.buffer.size()};
    }
    if (t.pipe.endpoint == 3 && t.is_in()) {
      if (to_host.empty())
        return {true, usb_status::ok, 0};
      const bytes p = reloco::take(to_host[0]);
      (void)to_host.try_pop_front();
      const std::size_t n = p.size() < t.buffer.size() ? p.size() : t.buffer.size();
      for (std::size_t i = 0; i < n; ++i)
        buf[i] = p[i];
      return {false, usb_status::ok, n};
    }
    return {false, usb_status::stall, 0};
  }
};

TEST(UsbCdcEcm, AttachReadsMacAndSelectsDataInterface) {
  const fixture f;
  ecm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_ecm ecm;
  ASSERT_TRUE(run(f.hcd, ecm.attach(*f.dev)).has_value());
  const hw::net_mac_address expect{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
  EXPECT_EQ(ecm.mac(), expect);
  EXPECT_EQ(ecm.mtu(), 1500u);
  EXPECT_EQ(d.set_interface_count, 1u);
  EXPECT_EQ(d.last_alt, 1);
  EXPECT_EQ(d.packet_filter, 0x0E);
  EXPECT_EQ(f.hcd->toggle_resets, 2u);
}

TEST(UsbCdcEcm, SendAddsZeroLengthPacketOnPacketBoundary) {
  const fixture f;
  ecm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_ecm ecm;
  ASSERT_TRUE(run(f.hcd, ecm.attach(*f.dev)).has_value());

  const bytes small = make_bytes(100, 0xA5);
  ASSERT_TRUE(run(f.hcd, ecm.send(net_test::as_span(small))).has_value());
  ASSERT_EQ(d.sent.size(), 1u);
  EXPECT_EQ(d.sent[0].size(), 100u);

  const bytes exact = make_bytes(128, 0x5A);
  ASSERT_TRUE(run(f.hcd, ecm.send(net_test::as_span(exact))).has_value());
  ASSERT_EQ(d.sent.size(), 3u);
  EXPECT_EQ(d.sent[1].size(), 128u);
  EXPECT_EQ(d.sent[2].size(), 0u);

  const bytes huge = make_bytes(1600, 0);
  auto r = run(f.hcd, ecm.send(net_test::as_span(huge)));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::invalid_argument);
}

TEST(UsbCdcEcm, ReceiveFrameThroughNetDeviceRef) {
  const fixture f;
  ecm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_ecm ecm;
  ASSERT_TRUE(run(f.hcd, ecm.attach(*f.dev)).has_value());

  hw::net_device_ref raw{ecm};
  auto mac = raw.mac_address();
  ASSERT_TRUE(mac.has_value());
  EXPECT_EQ((*mac)[5], 0x01);
  EXPECT_EQ(raw.mtu(), 1500u);
  auto up = raw.link_up();
  ASSERT_TRUE(up.has_value());
  EXPECT_TRUE(*up);

  ASSERT_TRUE(d.to_host.try_push_back(make_bytes(70, 0x11)).has_value());
  bytes buf = make_bytes(1514, 0);
  auto n = run(f.hcd, raw.receive(reloco::span<std::uint8_t>(buf.data(), buf.size())));
  ASSERT_TRUE(n.has_value());
  EXPECT_EQ(*n, 70u);
  EXPECT_EQ(buf[0], 0x11);
}

TEST(UsbCdcEcm, ReceiveWaitsForFrameAndCancels) {
  const fixture f;
  ecm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_ecm ecm;
  ASSERT_TRUE(run(f.hcd, ecm.attach(*f.dev)).has_value());
  bytes buf = make_bytes(1514, 0);
  auto t = ecm.receive(reloco::span<std::uint8_t>(buf.data(), buf.size()));
  t.resume();
  EXPECT_FALSE(t.done());
  EXPECT_EQ(f.hcd->pending_count(), 1u);
  ASSERT_TRUE(d.to_host.try_push_back(make_bytes(60, 7)).has_value());
  f.hcd->pump();
  ASSERT_TRUE(t.done());
  auto n = t.take();
  ASSERT_TRUE(n.has_value());
  EXPECT_EQ(*n, 60u);
}

TEST(UsbCdcEcm, AttachFailsOnBadMacString) {
  const fixture f;
  ecm_device d;
  d.set_string(4, "zz");
  ASSERT_TRUE(f.enumerate(d));
  usb::cdc_ecm ecm;
  auto r = run(f.hcd, ecm.attach(*f.dev));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::invalid_argument);
}

// ---------------------------------------------------------------------------------------------
// Mass storage (Bulk-Only Transport, SCSI)
// ---------------------------------------------------------------------------------------------

struct msc_device : sim_device {
  static constexpr std::size_t block = 512;
  static constexpr std::size_t blocks = 64;
  bytes disk;
  unsigned tur_failures = 2;
  unsigned reads = 0, writes = 0, syncs = 0, resets = 0;
  unsigned fail_status = 0; // next command completes with this CSW status (1 = failed, 2 = phase error)

  enum class st { idle, data_in, data_out, status } state = st::idle;
  std::uint32_t tag = 0;
  std::uint8_t csw_status = 0;
  bytes in_data;
  std::uint64_t out_lba = 0;
  std::size_t out_len = 0;

  msc_device() {
    disk = make_bytes(block * blocks, 0);
    for (std::size_t i = 0; i < disk.size(); ++i)
      disk[i] = static_cast<std::uint8_t>(i * 7 + i / 512);
    make_device_descriptor();
    put_config_header(cfg_desc, 1);
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 0, 0, 2, 8, 6, 0x50, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x81, 2, 64, 0, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x02, 2, 64, 0, 0})));
    finish_config();
  }

  reply class_request(usb_transfer &t) override {
    if (t.setup.request == 0xFE)
      return {false, usb_status::stall, 0}; // single-LUN devices may STALL GET_MAX_LUN
    if (t.setup.request == 0xFF) {
      ++resets;
      state = st::idle;
      return {};
    }
    return {false, usb_status::stall, 0};
  }

  static std::uint32_t be32(reloco::span<const std::uint8_t> p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
  }
  static void put_be32(bytes &b, std::uint32_t v) {
    push(b, static_cast<std::uint8_t>(v >> 24));
    push(b, static_cast<std::uint8_t>(v >> 16));
    push(b, static_cast<std::uint8_t>(v >> 8));
    push(b, static_cast<std::uint8_t>(v));
  }

  void execute(reloco::span<const std::uint8_t> cdb, std::uint32_t data_len, bool dir_in) {
    csw_status = static_cast<std::uint8_t>(fail_status);
    fail_status = 0;
    in_data = bytes{};
    state = st::status;
    switch (cdb[0]) {
    case 0x00:
      if (tur_failures > 0) {
        --tur_failures;
        csw_status = 1;
      }
      break;
    case 0x03:
      in_data = make_bytes(18, 0);
      state = st::data_in;
      break;
    case 0x25:
      put_be32(in_data, static_cast<std::uint32_t>(blocks - 1));
      put_be32(in_data, static_cast<std::uint32_t>(block));
      state = st::data_in;
      break;
    case 0x28: {
      ++reads;
      const std::uint64_t lba = be32(cdb.subspan(2));
      const std::size_t n = static_cast<std::size_t>(cdb[7] << 8 | cdb[8]);
      in_data = make_bytes(n * block, 0);
      for (std::size_t i = 0; i < in_data.size(); ++i)
        in_data[i] = disk[lba * block + i];
      state = st::data_in;
      break;
    }
    case 0x2A:
      ++writes;
      out_lba = be32(cdb.subspan(2));
      out_len = static_cast<std::size_t>(cdb[7] << 8 | cdb[8]) * block;
      state = st::data_out;
      break;
    case 0x35:
      ++syncs;
      break;
    default:
      csw_status = 1;
      break;
    }
    (void)data_len;
    (void)dir_in;
  }

  reply bulk(usb_transfer &t) override {
    const auto buf = xfer_buf(t);
    if (t.pipe.endpoint == 2 && !t.is_in()) {
      if (state == st::idle && t.buffer.size() == 31 && buf[0] == 'U' && buf[1] == 'S' && buf[2] == 'B' &&
          buf[3] == 'C') {
        tag = static_cast<std::uint32_t>(buf[4] | buf[5] << 8 | buf[6] << 16 | buf[7] << 24);
        execute(buf.subspan(15), 0, (buf[12] & 0x80) != 0);
        return {false, usb_status::ok, t.buffer.size()};
      }
      if (state == st::data_out && t.buffer.size() == out_len) {
        for (std::size_t i = 0; i < t.buffer.size(); ++i)
          disk[out_lba * block + i] = buf[i];
        state = st::status;
        return {false, usb_status::ok, t.buffer.size()};
      }
      return {false, usb_status::stall, 0};
    }
    if (t.pipe.endpoint == 1 && t.is_in()) {
      if (state == st::data_in) {
        const std::size_t n = in_data.size() < t.buffer.size() ? in_data.size() : t.buffer.size();
        for (std::size_t i = 0; i < n; ++i)
          buf[i] = in_data[i];
        state = st::status;
        return {false, usb_status::ok, n};
      }
      if (state == st::status) {
        const reloco::array<std::uint8_t, 13> csw{
            {'U', 'S', 'B', 'S', static_cast<std::uint8_t>(tag), static_cast<std::uint8_t>(tag >> 8),
             static_cast<std::uint8_t>(tag >> 16), static_cast<std::uint8_t>(tag >> 24), 0, 0, 0, 0, csw_status}};
        for (std::size_t i = 0; i < csw.size(); ++i)
          buf[i] = csw[i];
        state = st::idle;
        return {false, usb_status::ok, 13};
      }
    }
    return {false, usb_status::stall, 0};
  }
};

TEST(UsbMassStorage, AttachWaitsUntilReadyAndReadsCapacity) {
  const fixture f;
  msc_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());
  EXPECT_TRUE(msc.ready());
  EXPECT_EQ(msc.block_size(), 512u);
  EXPECT_EQ(msc.block_count(), 64u);
  EXPECT_EQ(d.tur_failures, 0u);
}

TEST(UsbMassStorage, AttachGivesUpWhenNeverReady) {
  const fixture f;
  msc_device d;
  d.tur_failures = 100;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  auto r = run(f.hcd, msc.attach(*f.dev));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::io_error);
  EXPECT_FALSE(msc.ready());
}

TEST(UsbMassStorage, ReadWriteRoundTrip) {
  const fixture f;
  msc_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());

  bytes buf = make_bytes(2 * 512, 0);
  ASSERT_TRUE(run(f.hcd, msc.read_blocks(3, reloco::span<std::uint8_t>(buf.data(), buf.size()))).has_value());
  for (std::size_t i = 0; i < buf.size(); ++i)
    ASSERT_EQ(buf[i], d.disk[3 * 512 + i]);

  const bytes data = make_bytes(512, 0xEE);
  ASSERT_TRUE(run(f.hcd, msc.write_blocks(10, net_test::as_span(data))).has_value());
  for (std::size_t i = 0; i < 512; ++i)
    ASSERT_EQ(d.disk[10 * 512 + i], 0xEE);
  EXPECT_EQ(d.writes, 1u);

  ASSERT_TRUE(run(f.hcd, msc.flush()).has_value());
  EXPECT_EQ(d.syncs, 1u);
}

TEST(UsbMassStorage, LargeReadIsSplitIntoChunks) {
  const fixture f;
  msc_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());
  bytes buf = make_bytes(64 * 512, 0);
  ASSERT_TRUE(run(f.hcd, msc.read_blocks(0, reloco::span<std::uint8_t>(buf.data(), buf.size()))).has_value());
  EXPECT_EQ(d.reads, 2u); // 32 KiB with 16 KiB chunks
  EXPECT_TRUE(net_test::bytes_equal(buf, d.disk));
}

TEST(UsbMassStorage, RejectsBadRanges) {
  const fixture f;
  msc_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());
  bytes buf = make_bytes(512, 0);
  auto oor = run(f.hcd, msc.read_blocks(64, reloco::span<std::uint8_t>(buf.data(), buf.size())));
  ASSERT_FALSE(oor.has_value());
  EXPECT_EQ(oor.error(), reloco::error::out_of_range);
  bytes odd = make_bytes(100, 0);
  auto bad = run(f.hcd, msc.read_blocks(0, reloco::span<std::uint8_t>(odd.data(), odd.size())));
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error(), reloco::error::invalid_argument);
  EXPECT_EQ(d.reads, 0u);
}

TEST(UsbMassStorage, CommandFailedStatusIsIoError) {
  const fixture f;
  msc_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());
  const bytes data = make_bytes(512, 1);
  d.fail_status = 1;
  auto r = run(f.hcd, msc.write_blocks(0, net_test::as_span(data)));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::io_error);
  EXPECT_EQ(d.resets, 0u);
  // The next command still works.
  EXPECT_TRUE(run(f.hcd, msc.flush()).has_value());
}

TEST(UsbMassStorage, PhaseErrorTriggersResetRecovery) {
  const fixture f;
  msc_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());
  d.fail_status = 2;
  auto r = run(f.hcd, msc.flush());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::io_error);
  EXPECT_EQ(d.resets, 1u);
  EXPECT_EQ(d.clear_halt_count, 2u); // both bulk endpoints
  EXPECT_TRUE(run(f.hcd, msc.flush()).has_value());
}

TEST(UsbMassStorage, AttachFailsWithoutBotInterface) {
  const fixture f;
  acm_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  auto r = run(f.hcd, msc.attach(*f.dev));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::not_found);
}

TEST(UsbMassStorage, BlockingAdapterThroughBlockDeviceRef) {
  const fixture f;
  msc_device d;
  f.hcd->defer = true; // every transfer completes only when the "IRQ" pump runs
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());

  reloco::cell<unsigned> calls{0};
  auto disk_pump = [&f, &calls]() noexcept {
    calls.set(calls.get() + 1);
    f.hcd->pump();
  };
  usb::usb_msc_block_device disk{msc, disk_pump, 100};
  hw::block_device_ref blk{disk};
  EXPECT_EQ(blk.block_size(), 512u);
  EXPECT_EQ(blk.block_count(), 64u);
  EXPECT_TRUE(blk.is_available());
  EXPECT_FALSE(blk.is_read_only());

  bytes buf = make_bytes(512, 0);
  ASSERT_TRUE(blk.try_read_blocks(5, reloco::span<std::uint8_t>(buf).as_writable_bytes()).has_value());
  for (std::size_t i = 0; i < 512; ++i)
    ASSERT_EQ(buf[i], d.disk[5 * 512 + i]);

  bytes w = make_bytes(512, 0x42);
  ASSERT_TRUE(blk.try_write_blocks(7, net_test::as_span(w).as_bytes()).has_value());
  EXPECT_EQ(d.disk[7 * 512], 0x42);
  ASSERT_TRUE(blk.try_flush().has_value());
  EXPECT_EQ(d.syncs, 1u);
  EXPECT_GT(calls.get(), 0u);
}

TEST(UsbMassStorage, BlockingAdapterTimesOutAndCancels) {
  const fixture f;
  msc_device d;
  ASSERT_TRUE(f.enumerate(d));
  usb::mass_storage msc;
  ASSERT_TRUE(run(f.hcd, msc.attach(*f.dev)).has_value());
  f.hcd->defer = true;

  reloco::cell<unsigned> calls{0};
  auto disk_pump = [&calls]() noexcept { calls.set(calls.get() + 1); };
  usb::usb_msc_block_device disk{msc, disk_pump, 10};
  hw::block_device_ref blk{disk};
  bytes buf = make_bytes(512, 0);
  auto r = blk.try_read_blocks(0, reloco::span<std::uint8_t>(buf).as_writable_bytes());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), reloco::error::timed_out);
  EXPECT_EQ(calls.get(), 10u);
  EXPECT_EQ(f.hcd->cancels, 1u);
  EXPECT_EQ(f.hcd->pending_count(), 0u);
}

// ---------------------------------------------------------------------------------------------
// bootldr::usb_stack: hot-plug + per-device driver coroutines
// ---------------------------------------------------------------------------------------------

namespace {

struct stack_env {
  const test_cell<fake_hcd> hcd{};
  const test_cell<bootldr_test::loop> io{};
  const usb_host_controller_ref ref{*hcd};
  const test_cell<bootldr::usb_stack> stack;
  reloco::cell<unsigned> attached{0}, unclaimed{0}, detached{0}, failed{0};
  reloco::cell<reloco::error> last_error{reloco::error::not_found};
  // driver bookkeeping
  reloco::cell<unsigned> started{0}, saw_disconnect{0}, cleaned{0};
  reloco::cell<bool> gone_flag_at_cleanup{false};
  reloco::cell<std::uint8_t> last_address{0};

  static bootldr::usb_stack_config config(std::size_t cfg_bytes) {
    bootldr::usb_stack_config c;
    c.poll_ms = 10;
    c.debounce_ms = 20;
    c.max_config_bytes = cfg_bytes;
    return c;
  }

  explicit stack_env(std::size_t cfg_bytes = 1024) : stack(io->r, ref, config(cfg_bytes)) {
    EXPECT_TRUE(stack->poll_with([this]() noexcept { service(); }).has_value());
    stack->on_event<&on_event>(*this);
  }

  void service() const noexcept {
    io->advance_ms(10);
    hcd->pump();
  }
  static void on_event(const stack_env &e, bootldr::usb_event_kind k, unsigned,
                       reloco::optional<const bootldr::usb_attached_device &>,
                       const reloco::result<void> &st) noexcept {
    switch (k) {
    case bootldr::usb_event_kind::attached:
      e.attached.set(e.attached.get() + 1);
      break;
    case bootldr::usb_event_kind::unclaimed:
      e.unclaimed.set(e.unclaimed.get() + 1);
      break;
    case bootldr::usb_event_kind::detached:
      e.detached.set(e.detached.get() + 1);
      break;
    case bootldr::usb_event_kind::enumeration_failed:
      e.failed.set(e.failed.get() + 1);
      if (!st)
        e.last_error.set(st.error());
      break;
    }
  }

  void rounds(int n) const {
    for (int i = 0; i < n; ++i)
      (void)io->r.poll();
  }

  void plug(sim_device &d) const {
    hcd->plug(d);
    hcd->changed = true;
  }
  void unplug() const {
    hcd->unplug();
    hcd->reset_done = false;
    hcd->changed = true;
  }
};

bool match_acm(const stack_env &, const usb::usb_device &d) noexcept {
  return d.config().find_interface(usb::usb_class::cdc, usb::cdc::subclass_acm).has_value();
}

void count_cleaned(const stack_env &e, const bootldr::usb_attached_device &) noexcept {
  e.cleaned.set(e.cleaned.get() + 1);
}

// Driver coroutine: blocks on a bulk IN (NAKed by the fake device), so an unplug must fail it.
reloco::local_task<void> acm_driver(const stack_env &e, const bootldr::usb_stack &stack,
                                    bootldr::usb_device_ptr dev) noexcept {
  e.started.set(e.started.get() + 1);
  e.last_address.set(dev->device().address());
  const usb_pipe in{dev->device().address(), 2, usb_direction::in, usb_transfer_type::bulk, 64, usb_speed::high, 0};
  reloco::array<std::uint8_t, 64> buf{};
  usb_completion c = co_await dev->device().controller().in(in, reloco::span<std::uint8_t>(buf));
  if (c.status == usb_status::disconnected)
    e.saw_disconnect.set(e.saw_disconnect.get() + 1);
  // A new transfer on the gone device is rejected right away.
  usb_completion again = co_await dev->device().controller().in(in, reloco::span<std::uint8_t>(buf));
  if (again.status != usb_status::disconnected)
    e.saw_disconnect.set(e.saw_disconnect.get() - 1);
  e.gone_flag_at_cleanup.set(dev->gone());
  (void)co_await reloco::io::wait_event(stack.io(), dev->gone_event());
  e.cleaned.set(e.cleaned.get() + 1);
  (void)stack;
}

} // namespace

TEST(UsbStack, PlugSpawnsDriverCoroutineAndUnplugFailsItsTransfers) {
  const stack_env e;
  ASSERT_TRUE(e.stack->add_driver(bootldr::usb_driver::bind<&match_acm, &acm_driver>(e)).has_value());
  ASSERT_TRUE(e.stack->start().has_value());
  acm_device d;

  e.rounds(5);
  EXPECT_EQ(e.started.get(), 0u); // nothing plugged in

  e.plug(d);
  e.rounds(20);
  EXPECT_EQ(e.attached.get(), 1u);
  EXPECT_EQ(e.started.get(), 1u);
  EXPECT_EQ(e.last_address.get(), 1);
  EXPECT_EQ(e.saw_disconnect.get(), 0u);
  ASSERT_TRUE(static_cast<bool>(e.stack->attached(0)));
  EXPECT_EQ(e.hcd->pending_count(), 1u); // driver is parked on its IN transfer

  bootldr::usb_device_ptr keep = e.stack->attached(0); // a user reference outlives the unplug

  e.unplug();
  e.rounds(40);
  EXPECT_EQ(e.detached.get(), 1u);
  EXPECT_FALSE(static_cast<bool>(e.stack->attached(0)));
  EXPECT_TRUE(keep->gone());
  EXPECT_EQ(e.saw_disconnect.get(), 1u); // the pending transfer and the retry both failed
  EXPECT_TRUE(e.gone_flag_at_cleanup.get());
  EXPECT_EQ(e.cleaned.get(), 1u); // coroutine saw gone_event and finished by itself
  EXPECT_EQ(e.hcd->pending_count(), 0u);
  EXPECT_EQ(keep->device().descriptor().vendor_id, 0x1234); // still readable

  // The address is reusable and the next device gets its own driver coroutine.
  e.hcd->unplug();
  acm_device d2;
  keep = bootldr::usb_device_ptr{};
  e.plug(d2);
  e.rounds(20);
  EXPECT_EQ(e.attached.get(), 2u);
  EXPECT_EQ(e.started.get(), 2u);
  EXPECT_EQ(e.last_address.get(), 1);
}

TEST(UsbStack, UnclaimedDeviceStaysUntilUnplugged) {
  const stack_env e;
  ASSERT_TRUE(e.stack->start().has_value()); // no drivers registered
  msc_device d;
  e.plug(d);
  e.rounds(20);
  EXPECT_EQ(e.unclaimed.get(), 1u);
  EXPECT_EQ(e.attached.get(), 0u);
  ASSERT_TRUE(static_cast<bool>(e.stack->attached(0)));
  bootldr::usb_device_ptr up = e.stack->attached(0);
  EXPECT_TRUE(up->device().configured());
  e.unplug();
  e.rounds(40);
  EXPECT_EQ(e.detached.get(), 1u);
}

TEST(UsbStack, EnumerationFailureIsReportedOnceAndNotRetried) {
  const stack_env e(16); // configuration buffer too small for the ACM descriptor
  ASSERT_TRUE(e.stack->start().has_value());
  acm_device d;
  e.plug(d);
  e.rounds(50);
  EXPECT_EQ(e.failed.get(), 1u);
  EXPECT_EQ(e.last_error.get(), reloco::error::capacity_exceeded);
  EXPECT_EQ(e.hcd->resets, 1u);
  EXPECT_FALSE(static_cast<bool>(e.stack->attached(0)));

  e.unplug();
  e.rounds(40);
  EXPECT_EQ(e.detached.get(), 0u); // never attached
}

TEST(UsbStack, QuickReplugIsDetachThenAttach) {
  const stack_env e;
  ASSERT_TRUE(e.stack->add_driver(bootldr::usb_driver::bind<&match_acm, &acm_driver>(e)).has_value());
  ASSERT_TRUE(e.stack->start().has_value());
  acm_device a, b;
  e.plug(a);
  e.rounds(20);
  ASSERT_EQ(e.started.get(), 1u);
  e.hcd->plug(b); // swapped between two polls: still connected but `changed`
  e.hcd->reset_done = false;
  e.hcd->changed = true;
  e.rounds(30);
  EXPECT_EQ(e.detached.get(), 1u);
  EXPECT_EQ(e.started.get(), 2u);
}

TEST(UsbStack, DriverDetachCallbackRuns) {
  const stack_env e;
  ASSERT_TRUE(e.stack->add_driver(bootldr::usb_driver::bind<&match_acm, &acm_driver, &count_cleaned>(e)).has_value());
  ASSERT_TRUE(e.stack->start().has_value());
  acm_device d;
  e.plug(d);
  e.rounds(20);
  ASSERT_EQ(e.saw_disconnect.get(), 0u);
  e.unplug();
  e.rounds(40);
  EXPECT_EQ(e.saw_disconnect.get(), 1u);
  EXPECT_EQ(e.cleaned.get(), 2u); // once from the detach callback, once from the coroutine
}

TEST(UsbStack, StopDetachesEverything) {
  const stack_env e;
  ASSERT_TRUE(e.stack->add_driver(bootldr::usb_driver::bind<&match_acm, &acm_driver>(e)).has_value());
  ASSERT_TRUE(e.stack->start().has_value());
  acm_device d;
  e.plug(d);
  e.rounds(20);
  ASSERT_EQ(e.started.get(), 1u);
  e.stack->stop();
  e.rounds(5);
  EXPECT_EQ(e.detached.get(), 1u);
  EXPECT_EQ(e.saw_disconnect.get(), 1u);
  EXPECT_EQ(e.cleaned.get(), 1u);
}

TEST(UsbEvent, NotifyBeforeWaitIsRemembered) {
  const usb::event e;
  e.notify();
  reloco::cell<int> stage{0};
  auto t = [](const usb::event &ev, const reloco::cell<int> &s) -> reloco::local_task<void> {
    co_await ev.wait();
    s.set(1);
    co_await ev.wait();
    s.set(2);
  }(e, stage);
  t.resume();
  EXPECT_EQ(stage.get(), 1); // first wait returned immediately
  EXPECT_FALSE(t.done());
  e.notify();
  EXPECT_EQ(stage.get(), 2);
  EXPECT_TRUE(t.done());
}

TEST(UsbByteRing, WrapsAndReportsFullness) {
  usb::byte_ring<8> r;
  EXPECT_TRUE(r.empty());
  const reloco::array<std::uint8_t, 10> in{{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}};
  EXPECT_EQ(r.push(reloco::span<const std::uint8_t>(in)), 8u);
  EXPECT_EQ(r.free(), 0u);
  reloco::array<std::uint8_t, 4> out{};
  EXPECT_EQ(r.pop(reloco::span<std::uint8_t>(out)), 4u);
  EXPECT_EQ(out[0], 1);
  EXPECT_EQ(r.push(reloco::span<const std::uint8_t>(in).first(3)), 3u);
  reloco::array<std::uint8_t, 8> all{};
  EXPECT_EQ(r.pop(reloco::span<std::uint8_t>(all)), 7u);
  EXPECT_EQ(all[3], 8);
  EXPECT_EQ(all[4], 1);
}

// ---------------------------------------------------------------------------------------------
// HID through input_device_ref
// ---------------------------------------------------------------------------------------------

namespace {

// A wireless receiver: a boot keyboard on interface 0 and a boot mouse on interface 1.
struct hid_device : sim_device {
  reloco::array<reloco::vec_deque<bytes>, 2> reports; // for the interrupt endpoints 1 and 2
  bytes leds;
  std::uint16_t led_value = 0;
  unsigned protocols = 0;
  unsigned idles = 0;
  bool no_report_descriptor = false;
  std::uint16_t protocol = 0xFFFF;

  hid_device() {
    make_device_descriptor();
    put_config_header(cfg_desc, 2);
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 0, 0, 1, 3, 1, 1, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x81, 3, 8, 0, 10})));
    append(cfg_desc, net_test::as_span(make_bytes({9, 4, 1, 0, 1, 3, 1, 2, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({9, 0x21, 0x11, 1, 0, 1, 0x22, 50, 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x82, 3, 8, 0, 10})));
    finish_config();
  }

  reply class_request(usb_transfer &t) override {
    const auto buf = xfer_buf(t);
    const usb_setup_packet &s = t.setup;
    if (s.request_type == 0x81 && s.request == usb::request::get_descriptor && s.value == 0x2200) {
      if (no_report_descriptor)
        return {false, usb_status::stall, 0};
      const reloco::span<const std::uint8_t> d =
          s.index == 0 ? hw::hid::boot_keyboard_descriptor.as_span() : hw::hid::boot_mouse_descriptor.as_span();
      for (std::size_t i = 0; i < d.size() && i < buf.size(); ++i)
        buf[i] = d[i];
      return {false, usb_status::ok, d.size()};
    }
    if (s.request_type == 0x21 && s.request == usb::hid::set_report) {
      leds = make_bytes(buf);
      led_value = s.value;
      return {false, usb_status::ok, t.buffer.size()};
    }
    if (s.request_type == 0x21 && s.request == usb::hid::set_protocol) {
      ++protocols;
      protocol = s.value;
      return {};
    }
    if (s.request_type == 0x21 && s.request == usb::hid::set_idle)
      ++idles;
    return {false, usb_status::stall, 0}; // SET_IDLE is optional
  }

  reply bulk(usb_transfer &t) override {
    if (t.pipe.type != usb_transfer_type::interrupt || !t.is_in() || t.pipe.endpoint > 2)
      return {false, usb_status::stall, 0};
    const std::size_t i = t.pipe.endpoint - 1u;
    if (reports[i].empty())
      return {true, usb_status::ok, 0};
    const bytes p = reloco::take(reports[i][0]);
    (void)reports[i].try_pop_front();
    const auto buf = xfer_buf(t);
    for (std::size_t k = 0; k < p.size(); ++k)
      buf[k] = p[k];
    return {false, usb_status::ok, p.size()};
  }
};

using test_hid = usb::usb_hid<32>;

} // namespace

TEST(UsbHid, KeyboardAndMouseOfOneDevice) {
  const fixture f;
  hid_device d;
  ASSERT_TRUE(f.enumerate(d));
  const test_hid keyboard, mouse;
  EXPECT_TRUE(test_hid::matches(*f.dev));
  EXPECT_TRUE(test_hid::matches(*f.dev, 1));
  EXPECT_FALSE(test_hid::matches(*f.dev, 2));
  reloco::array<std::uint8_t, 128> scratch{};
  ASSERT_TRUE(run(f.hcd, keyboard.attach(*f.dev, scratch.as_span())));
  ASSERT_TRUE(run(f.hcd, mouse.attach(*f.dev, scratch.as_span(), 1)));
  EXPECT_EQ(run(f.hcd, mouse.attach(*f.dev, scratch.as_span(), 2)).error(), reloco::error::not_found);
  EXPECT_EQ(d.protocols, 2u);
  EXPECT_EQ(d.protocol, 1); // the report protocol
  EXPECT_EQ(d.idles, 2u);

  usb::usb_hid_input keyboard_port(keyboard), mouse_port(mouse);
  const hw::input_device_ref keys{keyboard_port}, pointer{mouse_port};
  EXPECT_TRUE(keys.capabilities().has(hw::input_class::keyboard));
  EXPECT_TRUE(pointer.capabilities().has(hw::input_class::mouse));
  EXPECT_EQ(keys.capabilities().vendor_id, 0x1234);
  EXPECT_EQ(keys.try_read_event().error(), reloco::error::try_again);

  auto key_task = keyboard.run();
  auto mouse_task = mouse.run();
  key_task.resume();
  mouse_task.resume();
  (void)d.reports[0].try_push_back(make_bytes({0, 0, 0x0B, 0, 0, 0, 0, 0}));
  (void)d.reports[1].try_push_back(make_bytes({1, 5, 0xFB}));
  f.hcd->pump();
  EXPECT_EQ(keys.read_key(1).value(), 0x0B);
  EXPECT_EQ(pointer.try_read_event().value(), hw::make_button_event(hw::input_button::left, true));
  EXPECT_EQ(pointer.try_read_event().value(), hw::make_rel_event(hw::input_axis::x, 5));
  EXPECT_EQ(pointer.try_read_event().value(), hw::make_rel_event(hw::input_axis::y, -5));
  EXPECT_EQ(pointer.try_read_event().value(), hw::make_sync_event());
  EXPECT_FALSE(pointer.event_ready().value());

  // The device goes away with a key held: it does not stay down.
  ASSERT_TRUE(keys.flush());
  keyboard.detach();
  (void)d.reports[0].try_push_back(make_bytes({0, 0, 0x0B, 0, 0, 0, 0, 0}));
  f.hcd->pump();
  EXPECT_TRUE(key_task.done());
  EXPECT_EQ(keys.try_read_event().value(), hw::make_key_event(0x0B, hw::input_key_state::released));
}

TEST(UsbHid, WaitsForTheReader) {
  const fixture f;
  hid_device d;
  ASSERT_TRUE(f.enumerate(d));
  const test_hid keyboard;
  reloco::array<std::uint8_t, 128> scratch{};
  ASSERT_TRUE(run(f.hcd, keyboard.attach(*f.dev, scratch.as_span())));
  usb::usb_hid_input port(keyboard);
  const hw::input_device_ref keys{port};
  const reloco::cell<unsigned> calls{0};
  const auto count = [&calls]() noexcept { calls.set(calls.get() + 1); };
  ASSERT_TRUE(keys.set_callback(reloco::function_ref<void()>(count)));
  auto task = keyboard.run();
  task.resume();
  for (unsigned i = 0; i < 20; ++i)
    (void)d.reports[0].try_push_back(make_bytes({0, 0, static_cast<std::uint8_t>(i % 2 == 0 ? 4 : 0), 0, 0, 0, 0, 0}));
  for (unsigned i = 0; i < 30; ++i)
    f.hcd->pump();
  EXPECT_FALSE(d.reports[0].empty());
  EXPECT_EQ(calls.get(), 9u); // two events each, up to more than half of 32
  unsigned presses = 0, releases = 0;
  while (const auto e = keys.try_read_event()) {
    presses += e->type == hw::input_event_type::key && e->value == 1;
    releases += e->type == hw::input_event_type::key && e->value == 0;
    f.hcd->pump();
  }
  EXPECT_EQ(presses, 10u);
  EXPECT_EQ(releases, 10u);
  ASSERT_TRUE(keys.clear_callback());
}

TEST(UsbHid, Leds) {
  const fixture f;
  hid_device d;
  ASSERT_TRUE(f.enumerate(d));
  const test_hid keyboard;
  usb::usb_hid_input port(keyboard);
  const hw::input_device_ref keys{port};
  EXPECT_EQ(keys.set_leds(1).error(), reloco::error::not_initialized);
  reloco::array<std::uint8_t, 128> scratch{};
  ASSERT_TRUE(run(f.hcd, keyboard.attach(*f.dev, scratch.as_span())));
  auto task = keyboard.run_leds();
  task.resume();
  ASSERT_TRUE(keys.set_leds(static_cast<std::uint8_t>(hw::input_led::num_lock)));
  ASSERT_EQ(d.leds.size(), 1u);
  EXPECT_EQ(d.leds[0], 1);
  EXPECT_EQ(d.led_value, 0x0200);
  keyboard.detach();
  EXPECT_TRUE(task.done());
}

TEST(UsbHid, FallsBackToTheBootProtocol) {
  const fixture f;
  hid_device d;
  d.no_report_descriptor = true;
  ASSERT_TRUE(f.enumerate(d));
  const test_hid mouse;
  reloco::array<std::uint8_t, 128> scratch{};
  ASSERT_TRUE(run(f.hcd, mouse.attach(*f.dev, scratch.as_span(), 1)));
  EXPECT_EQ(d.protocol, 0);
  EXPECT_TRUE(mouse.capabilities().has(hw::input_class::mouse));
  EXPECT_EQ(run(f.hcd, mouse.attach(*f.dev, scratch.as_span().first(20))).error(), reloco::error::capacity_exceeded);
}

// ---------------------------------------------------------------------------------------------
// Hubs
// ---------------------------------------------------------------------------------------------

namespace {

// A high-speed hub with four ports.
struct RELOCO_OWNER sim_hub : sim_device {
  struct port {
    reloco::optional<sim_device &> dev{};
    std::uint16_t status = 0;
    std::uint16_t change = 0;
    unsigned resets = 0;
  };
  reloco::array<port, 4> ports{};
  bool status_endpoint_fails = false;

  explicit sim_hub(bool multi_tt = false) {
    make_device_descriptor();
    dev_desc[4] = 9;
    dev_desc[6] = multi_tt ? 2 : 1;
    put_config_header(cfg_desc, 1);
    append(cfg_desc,
           net_test::as_span(make_bytes({9, 4, 0, 0, 1, 9, 0, static_cast<std::uint8_t>(multi_tt ? 1 : 0), 0})));
    append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x81, 3, 1, 0, 12})));
    if (multi_tt) {
      append(cfg_desc, net_test::as_span(make_bytes({9, 4, 0, 1, 1, 9, 0, 2, 0})));
      append(cfg_desc, net_test::as_span(make_bytes({7, 5, 0x81, 3, 1, 0, 12})));
    }
    finish_config();
  }

  // Connects @p d; speed: status bit 9 for low, 10 for high, 0 for full.
  void plug(std::size_t p, sim_device &d, std::uint16_t speed) {
    RELOCO_UNSAFE("the tests stop driving the controller before the device goes") { ports[p].dev = test_pin(d); }
    ports[p].status = static_cast<std::uint16_t>(ports[p].status | 1 | speed);
    ports[p].change |= 1;
  }
  void unplug(std::size_t p) {
    ports[p].dev.reset();
    ports[p].status &= 0x100;
    ports[p].change |= 1;
  }

  reloco::optional<sim_device &> find(std::uint8_t a) & RELOCO_LIFETIMEBOUND override {
    if (a == address)
      return *this;
    for (port &p : ports)
      if (p.dev && (p.status & 2) != 0)
        if (auto d = p.dev->find(a))
          return d;
    return reloco::nullopt;
  }

  reply class_request(usb_transfer &t) override {
    const usb_setup_packet &s = t.setup;
    const auto buf = xfer_buf(t);
    if (s.request_type == 0xA0 && s.request == 6 && s.value == 0x2900) {
      const reloco::array<std::uint8_t, 9> d{9, 0x29, 4, 0x29, 0, 10, 0, 0, 0xFF}; // think time 1, 20 ms power-on
      for (std::size_t i = 0; i < d.size(); ++i)
        buf[i] = d[i];
      return {false, usb_status::ok, d.size()};
    }
    if (s.index == 0 || s.index > ports.size())
      return {false, usb_status::stall, 0};
    port &p = ports[s.index - 1u];
    if (s.request_type == 0xA3 && s.request == 0) {
      buf[0] = static_cast<std::uint8_t>(p.status);
      buf[1] = static_cast<std::uint8_t>(p.status >> 8);
      buf[2] = static_cast<std::uint8_t>(p.change);
      buf[3] = static_cast<std::uint8_t>(p.change >> 8);
      return {false, usb_status::ok, 4};
    }
    if (s.request_type != 0x23)
      return {false, usb_status::stall, 0};
    if (s.request == 3 && s.value == 8)
      p.status |= 0x100;
    if (s.request == 3 && s.value == 4 && p.dev) {
      ++p.resets;
      p.status |= 2;
      p.change |= 0x10;
      p.dev->address = 0;
      p.dev->config = 0;
    }
    if (s.request == 1 && s.value >= 16 && s.value <= 20)
      p.change = static_cast<std::uint16_t>(p.change & ~(1u << (s.value - 16)));
    return {};
  }

  reply bulk(usb_transfer &t) override { // the status change endpoint
    if (status_endpoint_fails)
      return {false, usb_status::bus_error, 0};
    std::uint8_t map = 0;
    for (std::size_t i = 0; i < ports.size(); ++i)
      if (ports[i].change != 0)
        map = static_cast<std::uint8_t>(map | (2u << i));
    if (map == 0)
      return {true, usb_status::ok, 0};
    xfer_buf(t)[0] = map;
    return {false, usb_status::ok, 1};
  }
};

} // namespace

TEST(UsbHub, StartsPowersPortsAndEnumeratesChildren) {
  const fixture f;
  sim_hub hub_dev(true);
  ASSERT_TRUE(f.enumerate(hub_dev));
  ASSERT_TRUE(usb::usb_hub::matches(*f.dev));
  const usb::usb_hub hub(*f.dev);
  EXPECT_EQ(run(f.hcd, hub.wait_change()).error(), reloco::error::not_initialized);
  ASSERT_TRUE(run(f.hcd, hub.start(*f.host)));
  EXPECT_EQ(hub.port_count(), 4u);
  EXPECT_EQ(f.hcd->last_hub.ports, 4);
  EXPECT_EQ(f.hcd->last_hub.think_time, 1);
  EXPECT_TRUE(f.hcd->last_hub.multi_tt);
  EXPECT_EQ(hub_dev.last_alt, 1);
  for (const auto &p : hub_dev.ports)
    EXPECT_EQ(p.status, 0x100);

  acm_device low;
  hub_dev.plug(2, low, 0x200);
  EXPECT_EQ(run(f.hcd, hub.wait_change()).value_or(0), 4u);
  const auto st = run(f.hcd, hub.port_status(2));
  ASSERT_TRUE(st);
  EXPECT_TRUE(st->connected && st->changed && !st->enabled);
  EXPECT_EQ(hub_dev.ports[2].change, 0);

  const test_cell<reloco::array<std::uint8_t, 512>> cfg{};
  const usb::usb_device child{f.ref, reloco::span<std::uint8_t>(*cfg)};
  ASSERT_TRUE(run(f.hcd, hub.enumerate(*f.host, 2, child)));
  EXPECT_EQ(low.address, 2);
  EXPECT_EQ(low.config, 1);
  EXPECT_EQ(child.speed(), usb_speed::low);
  const usb_route r = child.route();
  EXPECT_EQ(r.path, 3u);
  EXPECT_EQ(r.depth(), 1u);
  EXPECT_EQ(r.tt_address, 1);
  EXPECT_EQ(r.tt_port, 3);
  EXPECT_TRUE(r.tt_multi);
  EXPECT_EQ(child.control_pipe().route.path, 3u);
  EXPECT_EQ(f.hcd->last_forgotten.path, 3u);
  EXPECT_EQ(run(f.hcd, hub.enumerate(*f.host, 0, child)).error(), reloco::error::not_found);

  hub_dev.unplug(2);
  const auto gone = run(f.hcd, hub.port_status(2));
  ASSERT_TRUE(gone);
  EXPECT_FALSE(gone->connected);
}

TEST(UsbHub, RoutesNest) {
  usb_route a;
  a.root_port = 1;
  a.path = 0x3;
  usb_route b = a;
  b.path = 0x23;
  EXPECT_TRUE(a.contains(a));
  EXPECT_TRUE(a.contains(b));
  EXPECT_FALSE(b.contains(a));
  EXPECT_EQ(b.depth(), 2u);
  usb_route other = b;
  other.root_port = 0;
  EXPECT_FALSE(a.contains(other));
  other = a;
  other.path = 0x4;
  EXPECT_FALSE(a.contains(other));
  usb_route root;
  root.root_port = 1;
  EXPECT_TRUE(root.contains(b));
}

TEST(UsbStack, DevicesBehindNestedHubs) {
  const stack_env e;
  ASSERT_TRUE(e.stack->add_driver(bootldr::usb_driver::bind<&match_acm, &acm_driver>(e)).has_value());
  ASSERT_TRUE(e.stack->start().has_value());
  sim_hub outer, inner;
  acm_device first, second;
  outer.plug(0, first, 0);
  outer.plug(3, inner, 0x400);
  inner.plug(1, second, 0x200);
  e.hcd->plug(outer);
  e.rounds(200);
  const bootldr::usb_device_ptr top = e.stack->attached(0);
  ASSERT_TRUE(static_cast<bool>(top));
  ASSERT_TRUE(static_cast<bool>(e.stack->attached(*top, 0)));
  const bootldr::usb_device_ptr mid = e.stack->attached(*top, 3);
  ASSERT_TRUE(static_cast<bool>(mid));
  const bootldr::usb_device_ptr leaf = e.stack->attached(*mid, 1);
  ASSERT_TRUE(static_cast<bool>(leaf));
  EXPECT_EQ(leaf->device().route().path, 0x24u);
  EXPECT_EQ(leaf->device().route().tt_address, mid->device().address());
  EXPECT_EQ(e.attached.get(), 4u);
  EXPECT_EQ(e.started.get(), 2u);

  // One device goes and comes back: only it is affected.
  outer.unplug(0);
  e.rounds(100);
  EXPECT_FALSE(static_cast<bool>(e.stack->attached(*top, 0)));
  EXPECT_EQ(e.detached.get(), 1u);
  EXPECT_FALSE(leaf->gone());
  outer.plug(0, first, 0);
  e.rounds(100);
  EXPECT_TRUE(static_cast<bool>(e.stack->attached(*top, 0)));

  // The outer hub takes everything with it.
  e.hcd->unplug();
  e.rounds(100);
  EXPECT_TRUE(top->gone() && mid->gone() && leaf->gone());
  EXPECT_EQ(e.detached.get(), 5u);
  EXPECT_EQ(e.cleaned.get(), 3u);

  // And all of it works again.
  e.hcd->plug(outer);
  outer.address = 0;
  for (auto &p : outer.ports)
    p.status &= 0x701;
  e.rounds(200);
  EXPECT_EQ(e.attached.get(), 9u);
  e.stack->stop();
  EXPECT_EQ(e.detached.get(), 9u);
}

TEST(UsbStack, HubWithABrokenStatusEndpointIsPolled) {
  const stack_env e;
  ASSERT_TRUE(e.stack->add_driver(bootldr::usb_driver::bind<&match_acm, &acm_driver>(e)).has_value());
  ASSERT_TRUE(e.stack->start().has_value());
  sim_hub hub;
  hub.status_endpoint_fails = true;
  e.hcd->plug(hub);
  e.rounds(100);
  acm_device dev;
  hub.plug(1, dev, 0);
  e.rounds(200);
  EXPECT_EQ(e.started.get(), 1u);
}
