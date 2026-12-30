// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linux demo of the bootloader network stack: a "board" that talks SLIP or PPP over a
// pseudo-terminal (or a real serial device), answers ping and echoes UDP on port 7.
// See docs/netstack_linux_demo.md for binding it to the host's network stack.
//
//   netstack_linux_demo [--ppp] [--ip A.B.C.D] [--port N] [-v] [DEVICE]
//
// Without DEVICE a pty is created and its slave path is printed. Every IPv4 datagram crossing the
// link is logged through a microfmt logger (-v: also a hexdump of each one).

#include <structo/bootldr/netstack.hpp>
#include <structo/bootldr/udp_socket.hpp>
#include <structo/hw/ppp_device.hpp>
#include <structo/hw/slip_device.hpp>

#include <reloco/array.hpp>

#include <microfmt/formatters/hexdump.hpp>
#include <microfmt/log/logger.hpp>

#if RELOCO_HAS_COROUTINES

#include "posix_console.hpp"

#include <csignal>

#include <microfmt/formatters/reloco.hpp> // formats reloco::error by name
#include <reloco/c_fd.hpp>
#include <reloco/command_line.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

using namespace structo;

namespace {

// Shared by every function here, as a Rust `static`: the sink and the logger are Sync, used through `&self`.
const microfmt::log::stdout_color_sink<512> console;
const microfmt::log::basic_logger<1, 1024> logger("netdemo", console.as_sink());

constexpr std::size_t mtu = 1006;

using demo::now_ms;

reloco::local_task<void> echo_task(bootldr::udp_socket &s) noexcept {
  reloco::array<std::uint8_t, 512> buf{};
  for (;;) {
    auto rx = co_await s.receive_from(reloco::span<std::uint8_t>(buf));
    if (!rx)
      co_return;
    const net::ipv4_address from = rx->source.ipv4().value_or(net::ipv4_address{});
    logger.info("udp echo: {} bytes from {}.{}.{}.{}:{}", rx->size, from.octets[0], from.octets[1], from.octets[2],
                from.octets[3], rx->source_port);
    (void)co_await s.send_to(rx->source, rx->source_port, reloco::span<const std::uint8_t>(buf).first(rx->size));
  }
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
  if (pos != text.size())
    return false;
  out = net::ipv4_address{octets[0], octets[1], octets[2], octets[3]};
  return true;
}

struct reporter {
  const bootldr::netstack<mtu> &net;
  bool was_ready = false;
};

void report(reporter &r) noexcept {
  if (r.net.ready() == r.was_ready)
    return;
  r.was_ready = r.net.ready();
  if (r.was_ready) {
    const auto &a = r.net.config().address.octets;
    logger.info("network up, address {}.{}.{}.{}", a[0], a[1], a[2], a[3]);
  } else {
    logger.warn("network down");
  }
  logger.flush();
}

} // namespace

namespace {

reloco::string_view proto_name(std::uint8_t p) {
  switch (p) {
  case 1:
    return "ICMP";
  case 6:
    return "TCP";
  case 17:
    return "UDP";
  default:
    return "IP";
  }
}

// One log line per IPv4 datagram: direction, endpoints, protocol details.
void log_packet(reloco::string_view dir, reloco::span<const std::uint8_t> p, bool dump_hex) {
  if (p.size() < 20) {
    logger.warn("{} runt datagram, {} bytes", dir, p.size());
    return;
  }
  const std::size_t ihl = static_cast<std::size_t>(p[0] & 0x0f) * 4u;
  const std::uint8_t proto = p[9];
  if (proto == 17 && p.size() >= ihl + 8) {
    const unsigned sp = static_cast<unsigned>(p[ihl] << 8 | p[ihl + 1]);
    const unsigned dp = static_cast<unsigned>(p[ihl + 2] << 8 | p[ihl + 3]);
    logger.info("{} UDP {}.{}.{}.{}:{} -> {}.{}.{}.{}:{} len {}", dir, p[12], p[13], p[14], p[15], sp, p[16], p[17],
                p[18], p[19], dp, p.size());
  } else if (proto == 1 && p.size() >= ihl + 2) {
    logger.info("{} ICMP type {} {}.{}.{}.{} -> {}.{}.{}.{} len {}", dir, p[ihl], p[12], p[13], p[14], p[15], p[16],
                p[17], p[18], p[19], p.size());
  } else {
    logger.info("{} {} {}.{}.{}.{} -> {}.{}.{}.{} len {}", dir, proto_name(proto), p[12], p[13], p[14], p[15], p[16],
                p[17], p[18], p[19], p.size());
  }
  if (dump_hex)
    logger.debug("\n{}", microfmt::hexdump(p, 0));
}

// Wraps a polled backend (slip_device/ppp_device) and logs the datagrams passing through it.
template <class Dev> class RELOCO_POINTER logging_device {
public:
  logging_device(Dev &dev RELOCO_LIFETIMEBOUND, bool dump_hex) noexcept : dev_(dev), dump_hex_(dump_hex) {}
  [[nodiscard]] std::size_t mtu() const noexcept { return dev_.mtu(); }
  [[nodiscard]] reloco::result<bool> link_up() noexcept { return dev_.link_up(); }
  // A PPP device's link, forwarded so the netstack finds it through its one device handle.
  template <class D = Dev> auto link() noexcept RELOCO_LIFETIMEBOUND -> decltype(std::declval<D &>().link()) {
    return dev_.link();
  }
  [[nodiscard]] reloco::result<void> try_send(reloco::span<const std::uint8_t> f) noexcept {
    auto r = dev_.try_send(f);
    if (r)
      log_packet("tx", f, dump_hex_);
    return r;
  }
  [[nodiscard]] reloco::result<std::size_t> try_receive(reloco::span<std::uint8_t> f) noexcept {
    auto r = dev_.try_receive(f);
    if (r)
      log_packet("rx", reloco::span<const std::uint8_t>(f).first(*r), dump_hex_);
    return r;
  }

private:
  Dev &dev_;
  bool dump_hex_;
};

// Runs the stack over whichever framing was chosen; `Dev` is slip_device or ppp_device.
template <class Dev>
int run(Dev &dev, reloco::c_fd line, bool ppp, bool dump_hex, net::ipv4_config static_ip, std::uint16_t port) {
  logging_device<Dev> logged{dev, dump_hex};
  hw::polled_net_device<logging_device<Dev>> pnd{logged};
  hw::net_device_ref nic{pnd};

  bootldr::reactor r;
  if (!r.open())
    return 1;

  bootldr::netstack_config cfg;
  if (!ppp)
    cfg.static_ip = static_ip;
  bootldr::netstack<mtu> net{r, nic, cfg};
  if (!net.start()) // polls pnd every round; takes the PPP address from the link under it
    return 1;

  bootldr::udp_socket sock{net};
  auto bound = sock.bind(port);
  if (!bound) {
    logger.error("bind failed");
    return 1;
  }
  bootldr::task_handle<> echo(r); // ends the task before `sock` goes
  if (!echo.spawn(echo_task(sock)))
    return 1;

  // Every round: report, then sleep until the line has data (or 5 ms) instead of spinning.
  reporter rep{net};
  bootldr::reactor::poller each_round;
  each_round.on_poll([&r, &rep, line](const bootldr::reactor::poller &) noexcept {
    report(rep);
    (void)demo::readable(line, 5);
    if (demo::signal_flags::raised(SIGINT) || demo::signal_flags::raised(SIGTERM))
      r.stop();
  });
  each_round.start(r);
  (void)r.run();
  logger.info("bye");
  return 0; // the netstack stops as it goes, after the socket and the echo task
}

int usage(reloco::string_view argv0) {
  logger.error("usage: {} [--ppp] [--ip A.B.C.D] [--port N] [-v] [DEVICE]", argv0);
  logger.flush();
  return 2;
}

} // namespace

int main(int argc, char **argv) {
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }
  const reloco::string_view argv0 = args.empty() ? reloco::string_view("netstack_linux_demo") : args.program();
  bool ppp = false;
  bool dump_hex = false;
  net::ipv4_config ip{net::ipv4_address{192, 168, 7, 2}, net::ipv4_address{255, 255, 255, 255},
                      net::ipv4_address{192, 168, 7, 1}};
  std::uint16_t port = 7;
  reloco::optional<reloco::string_view> device;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const reloco::string_view arg = args[i];
    if (arg == "--ppp") {
      ppp = true;
    } else if (arg == "-v" || arg == "-vv") {
      dump_hex = true;
    } else if ((arg == "--ip" || arg == "--port") && i + 1 < args.size()) {
      ++i;
      if (arg == "--port") {
        port = reloco::command_line::parse_integer<std::uint16_t>(args[i]).value_or(0);
      } else if (!parse_ip(args[i], ip.address)) {
        logger.error("bad address");
        logger.flush();
        return 2;
      }
    } else if (!arg.empty() && arg[0] != '-') {
      device = arg;
    } else {
      return usage(argv0);
    }
  }

  // The line: the serial device given, or a new pseudo-terminal whose slave the peer (pppd, slattach) opens.
  reloco::optional<reloco::owned_c_fd> serial;
  reloco::optional<demo::pty_master> pty;
  if (device) {
    auto s = demo::open_serial(*device);
    if (!s) {
      logger.error("open {} failed: {}", *device, s.error());
      logger.flush();
      return 1;
    }
    serial.emplace(std::move(*s));
  } else {
    auto p = demo::pty_master::open();
    if (!p) {
      logger.error("open pty failed: {}", p.error());
      logger.flush();
      return 1;
    }
    pty.emplace(std::move(*p));
  }
  const reloco::c_fd line = serial ? (*serial).borrow() : (*pty).fd();
  demo::fd_uart uart{line};

  logger.set_level(dump_hex ? microfmt::log::level::debug : microfmt::log::level::info);
  logger.info("{} over {}, UDP echo on port {}", ppp ? "PPP" : "SLIP", device ? *device : (*pty).slave(), port);
  logger.flush();

  for (const int sig : {SIGINT, SIGTERM})
    (void)demo::signal_flags::watch(sig);

  if (ppp) {
    hw::ppp_device<mtu> dev{hw::uart_ref{uart}, &now_ms};
    return run(dev, line, true, dump_hex, ip, port);
  }
  hw::slip_device<mtu> dev{hw::uart_ref{uart}};
  return run(dev, line, false, dump_hex, ip, port);
}

#else

int main() { return 0; }

#endif
