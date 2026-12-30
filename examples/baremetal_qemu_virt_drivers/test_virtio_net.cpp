// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// virtio-net over PCI: a packet to QEMU's user-mode network and its answer, first polled, then by MSI-X. Then TCP over
// it, with QEMU's TCP and the host's programs at the other end, and IPv6 with QEMU as the router.

#include "board.hpp"

#include <structo/bootldr/netstack.hpp>
#include <structo/dma_region.hpp>
#include <structo/hw/ethernet_device.hpp>
#include <structo/hw/ethernet_nic.hpp>
#include <structo/hw/polled_net_device.hpp>
#include <structo/virtio/pci_transport.hpp>
#include <structo/virtio/virtio_net_driver.hpp>

#include <reloco/default_allocator.hpp>
#include <reloco/io/http_server.hpp>
#include <reloco/io/stream.hpp>

#include <cstdint>

namespace {

using transport = structo::virtio::pci_transport<>;
using driver = structo::virtio::virtio_net_driver<transport>;

alignas(64) reloco::array<std::uint8_t, driver::dma_bytes()> dma_memory;
driver::workspace work;

structo::dma_region dma() noexcept {
  return structo::dma_region(dma_memory.as_span(),
                             structo::phys_addr<void, structo::dma_bus_space>{
                                 static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dma_memory.data()))});
}

/** Asks who has 10.0.2.2, the gateway of QEMU's user network. */
bool send_arp(driver &drv) noexcept {
  reloco::array<std::uint8_t, 60> f{};
  const auto mac = drv.read_mac();
  constexpr reloco::array<std::uint8_t, 10> arp{0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 1};
  for (std::size_t i = 0; i < 6; ++i) {
    f[i] = 0xFF;
    f[6 + i] = f[22 + i] = mac[i];
  }
  for (std::size_t i = 0; i < arp.size(); ++i)
    f[12 + i] = arp[i];
  constexpr reloco::array<std::uint8_t, 4> from{10, 0, 2, 15}, to{10, 0, 2, 2};
  for (std::size_t i = 0; i < 4; ++i) {
    f[28 + i] = from[i];
    f[38 + i] = to[i];
  }
  return static_cast<bool>(drv.tx_submit(reloco::span<const std::uint8_t>(f.as_span())));
}

/** Whether the gateway's answer is among the frames received. */
bool take_answer(driver &drv) noexcept {
  bool found = false;
  while (const auto f = drv.rx_peek()) {
    found = found || (f->size() >= 42 && (*f)[12] == 0x08 && (*f)[13] == 0x06 && (*f)[21] == 2 && (*f)[28] == 10 &&
                      (*f)[31] == 2);
    drv.rx_release();
  }
  return found;
}

using stack = structo::bootldr::netstack<1500, true>;
using structo::bootldr::tcp_stream;

/** What the tasks report. */
struct tcp_seen {
  mutable std::size_t echoed = 0;
  mutable bool echo_ok = false;
  mutable bool refused = false;
  mutable unsigned served = 0;
  mutable bool pinged = false;
  mutable bool done = false; ///< The host got its answers.
};

constexpr std::size_t echo_bytes = 200'000;
std::byte pattern(std::size_t i) noexcept { return static_cast<std::byte>(i * 13 + (i >> 8)); }

reloco::local_task<void> send_pattern(const stack &net, const tcp_stream &s) {
  reloco::array<std::byte, 128> buf{};
  for (std::size_t at = 0; at < echo_bytes; at += buf.size()) {
    for (std::size_t i = 0; i < buf.size(); ++i)
      buf[i] = pattern(at + i);
    const std::size_t n = echo_bytes - at < buf.size() ? echo_bytes - at : buf.size();
    co_await co_await reloco::io::async_write(net.io(), s, reloco::span<const std::byte>(buf.as_span().first(n)));
  }
  co_await co_await reloco::io::async_finish(net.io(), s);
}

/** Through `cat` on the host (see run.sh): sends and receives at once, and ends its half first. */
reloco::local_task<void> echo(const stack &net, const tcp_seen &seen) {
  const auto s = co_await co_await structo::bootldr::tcp_connect(net, {10, 0, 2, 100}, 7);
  structo::bootldr::task_handle<> sender(net.io());
  co_await sender.spawn(send_pattern(net, s));
  reloco::array<std::byte, 128> buf{};
  bool ok = true;
  while (const std::size_t n = co_await co_await reloco::io::async_read_some(net.io(), s, buf.as_span())) {
    for (std::size_t i = 0; i < n; ++i)
      ok = ok && buf[i] == pattern(seen.echoed + i);
    seen.echoed += n;
  }
  seen.echo_ok = ok && seen.echoed == echo_bytes;
  const auto none = co_await structo::bootldr::tcp_connect(net, {10, 0, 2, 100}, 8);
  seen.refused = !none;
}

/** Answers curl on the host. */
reloco::local_task<void> serve(const stack &net, const tcp_seen &seen) {
  structo::bootldr::tcp_listener l(net);
  co_await l.listen(80);
  const reloco::io::http_server_options options;
  while (!seen.done) {
    const auto s = co_await co_await l.accept();
    reloco::io::http_server_connection<tcp_stream> c(options);
    co_await c.open(net.io(), s);
    for (;;) {
      const auto more = co_await c.next();
      if (!more || !*more)
        break;
      if (co_await c.respond(200, "text/plain", "hello from the guest\n"))
        ++seen.served;
      seen.done = seen.done || c.request().target == "/done";
    }
  }
}

constexpr structo::net::ipv6_address router{0xFEC0, 0, 0, 0, 0, 0, 0, 2};

/** Asks the router for an echo until one comes. */
reloco::local_task<void> ping(const stack &net, const tcp_seen &seen) {
  while (!seen.pinged) {
    reloco::array<std::uint8_t, 64> m{};
    const auto from = net.ip().source_for(router).ipv6();
    if (from) {
      const std::size_t n = co_await structo::net::build_icmpv6(structo::net::icmpv6_type::echo_request, 0, 0x00010002,
                                                                m.size() - 8, *from, router, m.as_span());
      (void)co_await net.ip().send_from(structo::net::ip_proto_icmpv6, *from, router,
                                        reloco::span<const std::uint8_t>(m.as_span()).first(n));
    }
    (void)co_await reloco::io::sleep_for(net.io(), reloco::duration::from_millis(200));
  }
}

void test_tcp(driver &drv) noexcept {
  structo::bootldr::reactor r;
  (void)r.open();
  structo::hw::ethernet_nic<driver> nic(drv);
  structo::hw::polled_net_device<decltype(nic)> frames(nic);
  const auto clock = []() noexcept -> std::uint64_t { return board::now_ms(); };
  reloco::array<structo::net::ipv6_neighbor, 8> neighbors{};
  const structo::net::ipv6_port v6(drv.read_mac(), neighbors.as_span());
  structo::hw::ethernet_device<1500, 8, true> eth(structo::hw::net_device_ref(frames), clock, v6);
  structo::bootldr::netstack_config cfg;
  cfg.dhcp = true;
  cfg.tcp.secret = reloco::siphash_key{board::now_ms(), 1}; // a real kernel has better
  const tcp_seen seen;
  stack net(r, structo::hw::net_device_ref(eth), cfg);
  if (!board::check(static_cast<bool>(net.start()), "tcp: stack started"))
    return;
  const auto run_until = [&](auto done, std::uint32_t ms) noexcept {
    return board::wait_until(
        [&] {
          (void)r.poll();
          return done();
        },
        ms);
  };
  board::check(run_until([&] { return net.ready(); }, 5000), "tcp: address by DHCP");
  structo::bootldr::task_handle<> client(r), server(r);
  (void)server.spawn(serve(net, seen));
  (void)client.spawn(echo(net, seen));
  net.set_packet_handler([&seen](const structo::net::ip_packet &p) noexcept {
    if (p.protocol == structo::net::ip_proto_icmpv6 && p.src == structo::net::ip_address(router) && p.payload[0] == 129)
      seen.pinged = true;
  });
  structo::bootldr::task_handle<> pinger(r);
  (void)pinger.spawn(ping(net, seen));
  board::check(run_until([&] { return net.ready_ipv6(); }, 10'000), "ipv6: address from the router's prefix");
  board::check(run_until([&] { return seen.pinged; }, 10'000), "ipv6: the router answers a ping");
  board::check(run_until([&] { return seen.echo_ok; }, 10'000), "tcp: 200 kB to the host and back");
  board::check(run_until([&] { return seen.refused; }, 5000), "tcp: a connection nobody takes fails");
  board::check(run_until([&] { return seen.done && seen.served >= 3; }, 10'000),
               "tcp: HTTP requests from the host answered");
  (void)run_until([] { return false; }, 100); // the last answer, and the end of the connection
}

} // namespace

void test_virtio_net() noexcept {
  const structo::pci::device *dev = board::find(0x1AF4, 0x1041);
  if (!board::check(dev != nullptr, "virtio-net: found on PCI"))
    return;
  const structo::pci::function fn(board::config(), dev->where);
  (void)fn.set_command(structo::pci::command::bus_master);

  reloco::array<structo::mmio_space_backend, 6> windows{};
  transport::bar_regs bars{};
  for (std::size_t i = 0; i < 6; ++i) {
    const auto &b = dev->bars[i];
    if (!b.decoded || b.decoded.kind == structo::pci::bar_kind::io)
      continue;
    windows[i] = board::map(b.cpu_address, b.decoded.size);
    bars[i] = structo::io_space_ref<structo::device_io_space>(windows[i]);
  }
  const auto t = transport::try_create(fn, bars);
  if (!board::check(static_cast<bool>(t), "virtio-net: register structures found"))
    return;
  {
    auto drv = driver::try_create(*t, work, dma());
    if (!board::check(static_cast<bool>(drv), "virtio-net: driver started"))
      return;
    const auto mac = drv->read_mac();
    board::check(mac[0] == 0x52 && mac[5] == 0x99, "virtio-net: MAC address");
    board::check(drv->link_up(), "virtio-net: link up");
    board::check(send_arp(*drv) && board::wait_until([&] { return take_answer(*drv); }),
                 "virtio-net: ARP answered (polled)");
    // Far more frames than buffers.
    bool all = true;
    for (int i = 0; i < 100 && all; ++i)
      all = send_arp(*drv) && board::wait_until([&] { return take_answer(*drv); });
    board::check(all, "virtio-net: 100 round trips");
    test_tcp(*drv);
    (void)drv->stop();
  }

  const auto msix = fn.find_msix();
  const auto block = board::allocate_msi(dev->where, 1);
  if (!board::check(msix && *msix && block, "virtio-net: MSI-X present"))
    return;
  structo::pci::msix_table<> table(bars[(*msix)->table_bar], (*msix)->table_offset, (*msix)->vectors);
  board::check(table.set(0, block->message) && fn.enable_msix(**msix), "virtio-net: MSI-X enabled");
  structo::virtio::virtio_net_options opts;
  opts.rx_vector = 0;
  auto drv = driver::try_create(*t, work, dma(), opts);
  if (!board::check(static_cast<bool>(drv), "virtio-net: restarted with an interrupt"))
    return;
  bool ok = true;
  for (std::uint32_t i = 0; i < 5 && ok; ++i) {
    (void)take_answer(*drv); // Finding the ring empty arms the interrupt.
    const std::uint32_t before = board::vector_hits[block->first];
    ok = send_arp(*drv) && board::wait_until([&] { return board::vector_hits[block->first] != before; }) &&
         take_answer(*drv);
  }
  board::check(ok, "virtio-net: ARP answered (MSI-X), five times");
  (void)drv->stop();
  (void)fn.disable_msix(**msix);
}
