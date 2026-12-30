// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linux demo: bootldr::usb_stack hands a (fake) USB device to a driver coroutine that brings up a
// bootldr::netstack on it, so the "board" gets an IPv4 network over USB. The USB device is simulated by
// usb_linux_fake.hpp and bridged to the Linux host; the real stack code (hot-plug, enumeration, class
// drivers, netstack) runs unchanged. For controlled test/CI/development setups only.
//
//   netstack_usb_demo [--mode ecm|ppp] [--tap NAME] [--ip A.B.C.D] [--port N] [--cycle SEC] [-v]
//
// Modes:
//   ecm  CDC-ECM Ethernet adapter <-> a TAP interface (needs CAP_NET_ADMIN or a pre-created TAP):
//          ip tuntap add dev structo1 mode tap user $USER
//          ip addr add 192.168.78.1/24 dev structo1 && ip link set structo1 up
//          ./netstack_usb_demo --tap structo1 --ip 192.168.78.2
//          ping 192.168.78.2
//   ppp  CDC-ACM serial port <-> a pty, PPP (LCP/IPCP) on top; the board gets its address from the peer:
//          ./netstack_usb_demo --mode ppp          # prints the pty path
//          pppd /dev/pts/N 115200 192.168.7.1:192.168.7.2 noauth local nodetach
//          ping 192.168.7.2
//
// UDP services on N (default 7): N echo, N+1 upper-case.   Try:  echo hi | nc -u -w1 <board ip> 7
//
// Hot-plug: `kill -USR1 <pid>` toggles the fake device's cable; `--cycle SEC` unplugs/replugs it every SEC
// seconds. On unplug the driver coroutine sees its transfers fail, tears the network down by itself and
// returns; on replug the stack spawns a fresh one.

#include <structo/bootldr/netstack.hpp>
#include <structo/bootldr/udp_socket.hpp>
#include <structo/bootldr/usb_stack.hpp>
#include <structo/hw/ethernet_device.hpp>
#include <structo/hw/polled_net_device.hpp>
#include <structo/hw/ppp_device.hpp>
#include <structo/usb/cdc_acm.hpp>
#include <structo/usb/cdc_ecm.hpp>

#include <reloco/array.hpp>

#include <microfmt/log/logger.hpp>

#if RELOCO_HAS_COROUTINES

#include "usb_linux_fake.hpp"

#include <csignal>
#include <microfmt/formatters/reloco.hpp> // formats reloco::error by name
#include <reloco/command_line.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <utility>

using namespace structo;

namespace {

// Shared by every function here, as a Rust `static`: the sink and the logger are Sync, used through `&self`.
const microfmt::log::stdout_color_sink<512> console;
const microfmt::log::basic_logger<1, 1024> logger("usbnet", console.as_sink());

constexpr std::size_t ip_mtu = 1500;

struct app_config {
  net::ipv4_address ip{192, 168, 78, 2}; // ecm mode only; ppp gets its address from the peer
  std::uint16_t port = 7;
};

// --- logging -----------------------------------------------------------------------------------------

void log_ipv4(reloco::string_view dir, reloco::span<const std::uint8_t> p) {
  const std::size_t len = p.size();
  if (len < 20) {
    logger.warn("{} runt datagram, {} bytes", dir, len);
    return;
  }
  const std::size_t ihl = static_cast<std::size_t>(p[0] & 0x0f) * 4u;
  const unsigned total = static_cast<unsigned>(p[2] << 8 | p[3]);
  if (p[9] == 17 && len >= ihl + 4)
    logger.info("{} UDP {}.{}.{}.{}:{} -> {}.{}.{}.{}:{} len {}", dir, p[12], p[13], p[14], p[15],
                static_cast<unsigned>(p[ihl] << 8 | p[ihl + 1]), p[16], p[17], p[18], p[19],
                static_cast<unsigned>(p[ihl + 2] << 8 | p[ihl + 3]), total);
  else
    logger.info("{} IPv4 {} {}.{}.{}.{} -> {}.{}.{}.{} len {}", dir, p[9] == 1 ? "ICMP" : "proto", p[12], p[13], p[14],
                p[15], p[16], p[17], p[18], p[19], total);
}

// Logged where the Ethernet frame crosses the fake USB wire.
void log_eth_frame(reloco::string_view dir, reloco::span<const std::uint8_t> f) {
  const std::size_t len = f.size();
  if (len < 14) {
    logger.warn("{} runt frame, {} bytes", dir, len);
    return;
  }
  const unsigned type = static_cast<unsigned>(f[12] << 8 | f[13]);
  const auto p = f.subspan(14);
  if (type == 0x0806 && len >= 14 + 28) {
    if (p[7] == 1)
      logger.info("{} ARP who-has {}.{}.{}.{} tell {}.{}.{}.{}", dir, p[24], p[25], p[26], p[27], p[14], p[15], p[16],
                  p[17]);
    else
      logger.info("{} ARP {}.{}.{}.{} is-at {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", dir, p[14], p[15], p[16], p[17],
                  p[8], p[9], p[10], p[11], p[12], p[13]);
  } else if (type == 0x0800) {
    log_ipv4(dir, p);
  } else {
    logger.info("{} ethertype {:04x} len {}", dir, type, len);
  }
}

// Wraps a polled backend (ppp_device) and logs the datagrams passing through it.
template <class Dev> class RELOCO_POINTER logging_device {
public:
  explicit logging_device(Dev &dev RELOCO_LIFETIMEBOUND) noexcept : dev_(dev) {}
  [[nodiscard]] std::size_t mtu() const noexcept { return dev_.mtu(); }
  [[nodiscard]] reloco::result<bool> link_up() noexcept { return dev_.link_up(); }
  // A PPP device's link, forwarded so the netstack finds it through its one device handle.
  template <class D = Dev> auto link() noexcept RELOCO_LIFETIMEBOUND -> decltype(std::declval<D &>().link()) {
    return dev_.link();
  }
  [[nodiscard]] reloco::result<void> try_send(reloco::span<const std::uint8_t> f) noexcept {
    auto r = dev_.try_send(f);
    if (r)
      log_ipv4("tx", f);
    return r;
  }
  [[nodiscard]] reloco::result<std::size_t> try_receive(reloco::span<std::uint8_t> f) noexcept {
    auto r = dev_.try_receive(f);
    if (r)
      log_ipv4("rx", f.first(*r));
    return r;
  }

private:
  Dev &dev_;
};

// --- UDP services ------------------------------------------------------------------------------------

reloco::local_task<void> echo_task(bootldr::udp_socket &s) noexcept {
  reloco::array<std::uint8_t, 512> buf{};
  for (;;) {
    auto rx = co_await s.receive_from(reloco::span<std::uint8_t>(buf));
    if (!rx)
      co_return;
    (void)co_await s.send_to(rx->source, rx->source_port, reloco::span<const std::uint8_t>(buf).first(rx->size));
  }
}

reloco::local_task<void> upper_task(bootldr::udp_socket &s) noexcept {
  reloco::array<std::uint8_t, 512> buf{};
  for (;;) {
    auto rx = co_await s.receive_from(reloco::span<std::uint8_t>(buf));
    if (!rx)
      co_return;
    for (std::size_t i = 0; i < rx->size; ++i)
      if (buf[i] >= 'a' && buf[i] <= 'z')
        buf[i] = static_cast<std::uint8_t>(buf[i] - 'a' + 'A');
    (void)co_await s.send_to(rx->source, rx->source_port, reloco::span<const std::uint8_t>(buf).first(rx->size));
  }
}

// Common tail of both drivers: bind the UDP services to the stack and park until the cable is pulled.
template <std::size_t Mtu>
reloco::local_task<void> serve_until_gone(bootldr::netstack<Mtu> &net, const bootldr::reactor &io,
                                          const bootldr::usb_attached_device &dev, std::uint16_t port) noexcept {
  bootldr::udp_socket echo_sock{net};
  bootldr::udp_socket upper_sock{net};
  if (!echo_sock.bind(port) || !upper_sock.bind(static_cast<std::uint16_t>(port + 1))) {
    logger.error("cannot bind UDP ports {}/{}", port, port + 1);
    co_return;
  }
  // Declared after the sockets: the handles end the tasks before the sockets are destroyed.
  bootldr::task_handle<> echo(io), upper(io);
  (void)echo.spawn(echo_task(echo_sock));
  (void)upper.spawn(upper_task(upper_sock));
  logger.info("UDP echo on {}, upper-case on {}", port, port + 1);

  // The device's gone_event is set on unplug; every transfer of this device fails from then on.
  (void)co_await reloco::io::wait_event(io, dev.gone_event());
}

void announce(const bootldr::usb_attached_device &dev, reloco::string_view what) {
  const auto &d = dev.device().descriptor();
  logger.info("{} on port {}: {:04x}:{:04x}", what, dev.port(), d.vendor_id, d.product_id);
}

// --- driver 1: CDC-ECM -> Ethernet -> IPv4 -------------------------------------------------------------

bool match_ecm(const app_config &, const usb::usb_device &d) noexcept {
  return d.config().find_interface(usb::usb_class::cdc, usb::cdc::subclass_ecm).has_value();
}

// Spawned by the usb_stack when an ECM adapter shows up. Everything it owns lives in this coroutine
// frame, so returning (after the unplug) tears the whole network down.
reloco::local_task<void> ecm_driver(const app_config &app, const bootldr::usb_stack &stack,
                                    bootldr::usb_device_ptr dev) noexcept {
  usb::cdc_ecm ecm;
  if (auto r = co_await ecm.attach(dev->device()); !r) {
    logger.error("ECM attach failed: error {}", static_cast<int>(r.error()));
    co_return;
  }
  const auto mac = ecm.mac();
  logger.info("USB Ethernet up, MAC {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", mac[0], mac[1], mac[2], mac[3], mac[4],
              mac[5]);

  {
    // Raw frames from the ECM adapter -> Ethernet layer (ARP, MAC filtering) -> IPv4 datagrams for the netstack.
    // The scope lends ecm to the network; it is detached once the network is gone.
    hw::net_device_ref raw{ecm};
    hw::ethernet_device<ip_mtu, 8> eth{raw, &usbfake::now_ms};
    hw::net_device_ref ip_side{eth};

    bootldr::netstack_config cfg;
    cfg.static_ip = net::ipv4_config::make_static(app.ip, net::ipv4_address{255, 255, 255, 0}, {});
    bootldr::netstack<ip_mtu> net{stack.io(), ip_side, cfg};
    if (net.start()) {
      logger.info("address {}.{}.{}.{}", app.ip.octets[0], app.ip.octets[1], app.ip.octets[2], app.ip.octets[3]);
      (void)co_await serve_until_gone(net, stack.io(), *dev, app.port);
      logger.info("USB Ethernet gone, shutting the network down");
    }
  }
  ecm.detach();
}

// --- driver 2: CDC-ACM -> UART -> PPP -> IPv4 ----------------------------------------------------------

bool match_acm(const app_config &, const usb::usb_device &d) noexcept {
  return d.config().find_interface(usb::usb_class::cdc, usb::cdc::subclass_acm).has_value();
}

reloco::local_task<void> ppp_driver(const app_config &app, const bootldr::usb_stack &stack,
                                    bootldr::usb_device_ptr dev) noexcept {
  const bootldr::reactor &io = stack.io();
  usb::cdc_acm<512, 512> acm;
  if (auto r = co_await acm.attach(dev->device()); !r) {
    logger.error("ACM attach failed: error {}", static_cast<int>(r.error()));
    co_return;
  }
  // Lent out as two pumps and the port: the pumps move bytes between the bulk endpoints and the UART rings and
  // end when the port detaches; PPP runs over the port.
  auto parts = acm.split();
  bootldr::task_handle<> rx(io), tx(io);
  (void)rx.spawn(parts.rx.run());
  (void)tx.spawn(parts.tx.run());
  logger.info("USB serial up, starting PPP");

  {
    // The board is up long before pppd is started on the host, so keep sending Configure-Requests
    // (every second) instead of giving up after the default 10 tries.
    net::ppp_config pcfg;
    pcfg.restart_ms = 1000;
    pcfg.max_configure = ~0u;
    hw::ppp_device<ip_mtu> ppp{hw::uart_ref{parts.port}, &usbfake::now_ms, pcfg};
    logging_device<hw::ppp_device<ip_mtu>> logged{ppp};
    hw::polled_net_device<logging_device<hw::ppp_device<ip_mtu>>> pnd{logged};
    hw::net_device_ref nic{pnd};

    bootldr::netstack<ip_mtu> net{io, nic};
    // pnd.poll() every round retries parked sends/receives of the polled device.
    // start() polls pnd every round and takes the address and gateway from IPCP, through nic.
    if (net.start()) {
      (void)co_await serve_until_gone(net, io, *dev, app.port);
      logger.info("USB serial gone, shutting the network down");
    }
    net.stop();
  }

  parts.port.detach(); // wakes the pumps; they must finish before `acm` is destroyed
  (void)co_await rx.join();
  (void)co_await tx.join();
}

// --- demo plumbing -----------------------------------------------------------------------------------

void on_usb_event(const app_config &, bootldr::usb_event_kind kind, unsigned port,
                  reloco::optional<const bootldr::usb_attached_device &> dev, const reloco::result<void> &st) noexcept {
  switch (kind) {
  case bootldr::usb_event_kind::attached:
    if (dev)
      announce(*dev, "device attached, driver started");
    break;
  case bootldr::usb_event_kind::unclaimed:
    if (dev)
      announce(*dev, "device attached, no driver");
    break;
  case bootldr::usb_event_kind::detached:
    logger.warn("device detached from port {}", port);
    break;
  case bootldr::usb_event_kind::enumeration_failed:
    logger.error("enumeration failed on port {}: error {}", port, st ? 0 : static_cast<int>(st.error()));
    break;
  }
  logger.flush();
}

// Runs once per scheduler round: services the fake controller and plays with the cable.
// The board: the cable (plugged by SIGUSR1, the --cycle timer and once at start) and the controller's IRQ.
struct board {
  usbfake::hcd &hcd;
  usbfake::device &dev;
  std::uint64_t cycle_ms = 0;
  std::uint64_t next_toggle = 0;
  bool toggle = true; // the board plugs the cable on its first round (the stack holds the controller)
};

void service(board &b) noexcept {
  const std::uint64_t now = usbfake::now_ms();
  if (b.cycle_ms && now >= b.next_toggle) {
    b.toggle = true;
    b.next_toggle = now + b.cycle_ms;
  }
  if (demo::signal_flags::take(SIGUSR1))
    b.toggle = true;
  if (b.toggle) {
    b.toggle = false;
    if (b.hcd.plugged()) {
      logger.warn("-- cable pulled --");
      b.hcd.unplug();
    } else {
      logger.warn("-- cable plugged --");
      b.hcd.plug(b.dev);
    }
    logger.flush();
  }
  b.hcd.pump();
}

bool parse_ip(reloco::string_view text, net::ipv4_address &out) {
  reloco::array<std::uint8_t, 4> octets{};
  std::size_t pos = 0;
  for (std::size_t k = 0; k < octets.size(); ++k) {
    if (k > 0) {
      if (pos >= text.size() || text[pos] != '.')
        return false;
      ++pos;
    }
    unsigned v = 0;
    std::size_t digits = 0;
    for (; pos < text.size() && text[pos] >= '0' && text[pos] <= '9'; ++pos, ++digits) {
      v = v * 10 + static_cast<unsigned>(text[pos] - '0');
      if (v > 255)
        return false;
    }
    if (digits == 0)
      return false;
    octets[k] = static_cast<std::uint8_t>(v);
  }
  out = net::ipv4_address{octets[0], octets[1], octets[2], octets[3]};
  return true;
}

// Lenient decimal parse (stops at the first non-digit, like atoi for non-negative input).
int usage(reloco::string_view argv0) {
  logger.error("usage: {} [--mode ecm|ppp] [--tap NAME] [--ip A.B.C.D] [--port N] [--cycle SEC] [-v]", argv0);
  logger.flush();
  return 2;
}

} // namespace

int main(int argc, char **argv) {
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }
  const reloco::string_view argv0 = args.empty() ? reloco::string_view("netstack_usb_demo") : args.program();
  bool ppp = false;
  reloco::string_view tap_name = "structo1";
  unsigned cycle_s = 0;
  app_config app;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const reloco::string_view arg = args[i];
    if (arg == "-v") {
      logger.set_level(microfmt::log::level::debug);
      continue;
    }
    if (i + 1 >= args.size())
      return usage(argv0);
    ++i;
    const reloco::string_view value = args[i];
    if (arg == "--mode" && (value == "ppp" || value == "ecm")) {
      ppp = value == "ppp";
    } else if (arg == "--tap") {
      tap_name = value;
    } else if (arg == "--ip") {
      if (!parse_ip(value, app.ip))
        return usage(argv0);
    } else if (arg == "--port") {
      app.port = reloco::command_line::parse_integer<std::uint16_t>(value).value_or(0);
    } else if (arg == "--cycle") {
      cycle_s = reloco::command_line::parse_integer<unsigned>(value).value_or(0);
    } else {
      return usage(argv0);
    }
  }

  // The "wire" side of the fake device: a pseudo-terminal for PPP, a TAP interface for Ethernet.
  reloco::optional<demo::pty_master> pty;
  reloco::optional<reloco::owned_c_fd> tap;
  if (ppp) {
    auto p = demo::pty_master::open();
    if (!p) {
      logger.error("open pty failed: {}", p.error());
      logger.flush();
      return 1;
    }
    pty.emplace(std::move(*p));
  } else {
    auto t = demo::open_tap(tap_name);
    if (!t) {
      logger.error("open TAP failed: {}: needs /dev/net/tun and CAP_NET_ADMIN or a pre-created interface", t.error());
      logger.flush();
      return 1;
    }
    tap.emplace(std::move(*t));
  }
  const reloco::c_fd wire = pty ? (*pty).fd() : (*tap).borrow();

  // Declaration order matters: the controller and device must outlive the reactor (whose coroutines
  // still reference them) and the stack.
  usbfake::ecm_device ecm_dev{wire, "025354555342", &log_eth_frame};
  usbfake::acm_device acm_dev{wire};
  usbfake::device &dev = ppp ? static_cast<usbfake::device &>(acm_dev) : static_cast<usbfake::device &>(ecm_dev);
  usbfake::hcd hcd;
  hw::usb_host_controller_ref hcd_ref{hcd};

  bootldr::reactor r;
  if (!r.open())
    return 1;

  bootldr::usb_stack_config ucfg;
  ucfg.poll_ms = 20;
  ucfg.debounce_ms = 50;
  // The board (the cable and the controller's IRQ) before the stack that polls it.
  board brd{hcd, dev, std::uint64_t{cycle_s} * 1000u, usbfake::now_ms() + std::uint64_t{cycle_s} * 1000u};
  bootldr::usb_stack stack{r, hcd_ref, ucfg};
  stack.on_event<&on_usb_event>(std::as_const(app));
  if (!stack.add_driver(bootldr::usb_driver::bind<&match_ecm, &ecm_driver>(std::as_const(app))) ||
      !stack.add_driver(bootldr::usb_driver::bind<&match_acm, &ppp_driver>(std::as_const(app))) ||
      !stack.poll_with([&brd]() noexcept { service(brd); }) || !stack.start()) {
    logger.error("cannot start the USB stack");
    logger.flush();
    return 1;
  }

  for (const int sig : {SIGINT, SIGTERM, SIGUSR1})
    (void)demo::signal_flags::watch(sig);
  logger.info("============================================================");
  logger.info(">>> NEXT STEP: run this in another terminal <<<");
  if (pty) {
    logger.info("    sudo pppd {} 115200 192.168.7.1:192.168.7.2 noauth local nodetach", (*pty).slave());
    logger.info("    (the board keeps retrying until pppd answers)");
    logger.info("then test: echo hi | nc -u -w1 192.168.7.2 {}   # echo; {} = upper-case", app.port, app.port + 1);
  } else {
    logger.info("    sudo ip addr add 192.168.78.1/24 dev {} && sudo ip link set {} up", tap_name, tap_name);
    logger.info("then test: echo hi | nc -u -w1 <--ip address> {}   # echo; {} = upper-case", app.port, app.port + 1);
  }
  logger.info("============================================================");
  logger.info("plugging the fake USB {} adapter (kill -USR1 {} toggles the cable)", ppp ? "serial" : "Ethernet",
              demo::process_id());
  logger.flush();

  // Every round: sleep until the host side has data (or a few ms) instead of spinning.
  bootldr::reactor::poller each_round;
  each_round.on_poll([&r, wire](const bootldr::reactor::poller &) noexcept {
    (void)demo::readable(wire, 5);
    if (demo::signal_flags::raised(SIGINT) || demo::signal_flags::raised(SIGTERM))
      r.stop();
  });
  each_round.start(r);
  (void)r.run();
  (void)each_round.stop();

  // Detach everything and give the driver coroutines a few rounds to clean up before the objects they use go away.
  stack.stop();
  r.restart();
  for (int i = 0; i < 50; ++i)
    (void)r.poll();
  logger.info("bye");
  logger.flush();
  return 0;
}

#else

int main() { return 0; }

#endif
