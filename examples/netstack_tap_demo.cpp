// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linux demo of the bootloader network stack as an Ethernet host on a TAP interface: the "board"
// gets its own MAC and IPv4 address, resolves neighbours with ARP, answers ping and echoes UDP.
// For controlled test/CI/development setups only; it needs CAP_NET_ADMIN (or a pre-created TAP
// owned by you).
//
//   netstack_tap_demo [--tap NAME] [--ip A.B.C.D] [--port N] [-v]
//
// Every Ethernet frame crossing the TAP is logged (-v: also a hexdump of each one).
//
// UDP services (N defaults to 7): N echo, N+1 upper-case (replies with the datagram upper-cased),
// N+2 uptime (any datagram is answered with the board's uptime in milliseconds as text).
//
// Setup (as root), then talk to the board from the host:
//   ip tuntap add dev structo0 mode tap user $USER
//   ip addr add 192.168.77.1/24 dev structo0 && ip link set structo0 up
//   ./netstack_tap_demo --tap structo0 --ip 192.168.77.2
//   ping 192.168.77.2
//   echo hi | nc -u -w1 192.168.77.2 7     # echo
//   echo hi | nc -u -w1 192.168.77.2 8     # HI
//   echo ? | nc -u -w1 192.168.77.2 9      # uptime

#include <structo/bootldr/netstack.hpp>
#include <structo/bootldr/udp_socket.hpp>
#include <structo/hw/ethernet_device.hpp>
#include <structo/hw/ethernet_nic.hpp>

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
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

using namespace structo;
using demo::now_ms;

namespace {

// Shared by every function here, as a Rust `static`: the sink and the logger are Sync, used through `&self`.
const microfmt::log::stdout_color_sink<512> console;
const microfmt::log::basic_logger<1, 1024> logger("tapdemo", console.as_sink());

constexpr std::size_t ip_mtu = 1500;
constexpr hw::net_mac_address board_mac{0x02, 0x53, 0x54, 0x52, 0x00, 0x01}; // locally administered

void log_frame(reloco::string_view dir, reloco::span<const std::uint8_t> f, bool dump_hex) {
  auto eth = net::parse_ethernet(f);
  if (!eth) {
    logger.warn("{} runt frame, {} bytes", dir, f.size());
    return;
  }
  const hw::net_mac_address &d = eth->dst;
  const hw::net_mac_address &s = eth->src;
  const auto &p = eth->payload;
  if (eth->ethertype == net::arp_ethertype && p.size() >= 28) {
    if (p[7] == 1)
      logger.info("{} ARP who-has {}.{}.{}.{} tell {}.{}.{}.{}", dir, p[24], p[25], p[26], p[27], p[14], p[15], p[16],
                  p[17]);
    else
      logger.info("{} ARP {}.{}.{}.{} is-at {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", dir, p[14], p[15], p[16], p[17],
                  p[8], p[9], p[10], p[11], p[12], p[13]);
  } else if (eth->ethertype == net::ipv4_ethertype && p.size() >= 20) {
    const std::size_t ihl = static_cast<std::size_t>(p[0] & 0x0f) * 4u;
    const unsigned total = static_cast<unsigned>(p[2] << 8 | p[3]); // excludes Ethernet padding
    const reloco::string_view proto = p[9] == 1 ? "ICMP" : p[9] == 6 ? "TCP" : p[9] == 17 ? "UDP" : "IP";
    if (p[9] == 17 && p.size() >= ihl + 4)
      logger.info("{} IPv4 UDP {}.{}.{}.{}:{} -> {}.{}.{}.{}:{} len {}", dir, p[12], p[13], p[14], p[15],
                  static_cast<unsigned>(p[ihl] << 8 | p[ihl + 1]), p[16], p[17], p[18], p[19],
                  static_cast<unsigned>(p[ihl + 2] << 8 | p[ihl + 3]), total);
    else
      logger.info("{} IPv4 {} {}.{}.{}.{} -> {}.{}.{}.{} len {}", dir, proto, p[12], p[13], p[14], p[15], p[16], p[17],
                  p[18], p[19], total);
  } else {
    logger.info("{} ethertype {:04x} {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} -> "
                "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} len {}",
                dir, eth->ethertype, s[0], s[1], s[2], s[3], s[4], s[5], d[0], d[1], d[2], d[3], d[4], d[5], f.size());
  }
  if (dump_hex)
    logger.debug("\n{}", microfmt::hexdump(f, 0));
}

// The TAP as the "hardware" of an ethernet_nic: it owns the descriptor, closed when the driver goes, after
// everything that uses it.
struct tap_driver {
  static constexpr std::size_t max_frame_size = ip_mtu + net::ethernet_header_size;

  explicit tap_driver(reloco::owned_c_fd tap, bool dump) noexcept : fd(std::move(tap)), dump_hex(dump) {}
  tap_driver(const tap_driver &) = delete;
  tap_driver &operator=(const tap_driver &) = delete;

  reloco::owned_c_fd fd;
  bool dump_hex = false;
  reloco::array<std::uint8_t, max_frame_size> rx_buf{};
  std::size_t rx_len = 0; // > 0: a frame is held for rx_peek()/rx_release()

  hw::net_mac_address read_mac() noexcept { return board_mac; }
  bool link_up() noexcept { return true; }

  // TX: hand one frame (already padded by ethernet_nic) to the "hardware". A TAP write is one whole frame.
  reloco::result<void> tx_submit(reloco::span<const std::uint8_t> frame) noexcept {
    const auto n = fd.borrow().write(frame.as_bytes());
    if (!n)
      return reloco::unexpected(n.error()); // try_again while the queue is full
    if (*n != frame.size())
      return reloco::unexpected(reloco::error::invalid_state);
    log_frame("tx", frame, dump_hex);
    return {};
  }

  // RX: view the oldest completed frame; stays valid until rx_release().
  reloco::result<reloco::span<const std::uint8_t>> rx_peek() noexcept RELOCO_LIFETIMEBOUND {
    if (rx_len == 0) {
      const auto n = fd.borrow().read(reloco::span<std::uint8_t>(rx_buf).as_writable_bytes());
      if (!n || *n == 0)
        return reloco::unexpected(reloco::error::try_again);
      rx_len = *n;
      log_frame("rx", reloco::span<const std::uint8_t>(rx_buf).first(rx_len), dump_hex);
    }
    return reloco::span<const std::uint8_t>(rx_buf).first(rx_len);
  }

  // RX: give the frame's slot back.
  void rx_release() noexcept { rx_len = 0; }
};

reloco::local_task<void> echo_task(bootldr::udp_socket &s) noexcept {
  reloco::array<std::uint8_t, 1024> buf{};
  for (;;) {
    auto rx = co_await s.receive_from(reloco::span<std::uint8_t>(buf));
    if (!rx)
      co_return;
    (void)co_await s.send_to(rx->source, rx->source_port, reloco::span<const std::uint8_t>(buf).first(rx->size));
  }
}

reloco::local_task<void> upper_task(bootldr::udp_socket &s) noexcept {
  reloco::array<std::uint8_t, 1024> buf{};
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

reloco::local_task<void> uptime_task(bootldr::udp_socket &s, std::uint64_t start_ms) noexcept {
  reloco::array<std::uint8_t, 16> req{};
  for (;;) {
    auto rx = co_await s.receive_from(reloco::span<std::uint8_t>(req));
    if (!rx)
      co_return;
    reloco::array<std::uint8_t, 24> out{};
    std::size_t n = 0;
    std::uint64_t v = now_ms() - start_ms;
    do {
      out[n++] = static_cast<std::uint8_t>('0' + v % 10);
      v /= 10;
    } while (v != 0);
    for (std::size_t i = 0; i < n / 2; ++i) {
      const std::uint8_t t = out[i];
      out[i] = out[n - 1 - i];
      out[n - 1 - i] = t;
    }
    out[n++] = '\n';
    (void)co_await s.send_to(rx->source, rx->source_port, reloco::span<const std::uint8_t>(out).first(n));
  }
}

// Logs when the network goes up or down.
struct reporter {
  const bootldr::netstack<ip_mtu> &net;
  bool was_ready = false;
};

void report(reporter &r) noexcept {
  if (r.net.ready() == r.was_ready)
    return;
  r.was_ready = r.net.ready();
  const auto &a = r.net.config().address.octets;
  if (r.was_ready)
    logger.info("network up, address {}.{}.{}.{}", a[0], a[1], a[2], a[3]);
  else
    logger.warn("network down");
  logger.flush();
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

int usage(reloco::string_view argv0) {
  logger.error("usage: {} [--tap NAME] [--ip A.B.C.D] [--port N] [-v]", argv0);
  logger.flush();
  return 2;
}

} // namespace

int main(int argc, char **argv) {
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }
  const reloco::string_view argv0 = args.empty() ? reloco::string_view("netstack_tap_demo") : args.program();
  reloco::string_view tap_name = "structo0";
  net::ipv4_address ip{192, 168, 77, 2};
  std::uint16_t port = 7;
  bool dump_hex = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const reloco::string_view arg = args[i];
    if (arg == "-v") {
      dump_hex = true;
      continue;
    }
    if (i + 1 >= args.size())
      return usage(argv0);
    ++i;
    const reloco::string_view value = args[i];
    if (arg == "--tap") {
      tap_name = value;
    } else if (arg == "--ip") {
      if (!parse_ip(value, ip)) {
        logger.error("bad address");
        logger.flush();
        return 2;
      }
    } else if (arg == "--port") {
      port = reloco::command_line::parse_integer<std::uint16_t>(value).value_or(0);
    } else {
      return usage(argv0);
    }
  }

  logger.set_level(dump_hex ? microfmt::log::level::debug : microfmt::log::level::info);
  auto tap = demo::open_tap(tap_name);
  if (!tap) {
    logger.error("open TAP failed: {}: needs /dev/net/tun and CAP_NET_ADMIN or a pre-created interface", tap.error());
    logger.flush();
    return 1;
  }
  tap_driver drv{std::move(*tap), dump_hex};

  // Raw frames from the TAP -> Ethernet layer (ARP, MAC filtering) -> IPv4 datagrams for the netstack.
  hw::ethernet_nic<tap_driver> nic{drv}; // validates/pads frames, strips FCS, counts
  hw::polled_net_device<decltype(nic)> raw_pnd{nic};
  hw::net_device_ref raw{raw_pnd};
  hw::ethernet_device<ip_mtu, 8> eth{raw, now_ms, nullptr};
  hw::net_device_ref ip_side{eth};

  bootldr::reactor r;
  if (!r.open())
    return 1;

  bootldr::netstack_config cfg;
  cfg.static_ip =
      net::ipv4_config::make_static(ip, net::ipv4_address{255, 255, 255, 0}, {}); // no gateway: same subnet only
  bootldr::netstack<ip_mtu> net{r, ip_side, cfg};
  if (!net.start()) // polls raw_pnd and runs eth's ARP upkeep, both through ip_side
    return 1;

  bootldr::udp_socket echo_sock{net};
  bootldr::udp_socket upper_sock{net};
  bootldr::udp_socket uptime_sock{net};
  if (!echo_sock.bind(port) || !upper_sock.bind(static_cast<std::uint16_t>(port + 1)) ||
      !uptime_sock.bind(static_cast<std::uint16_t>(port + 2)))
    return 1;
  // The handles end the tasks before the sockets go.
  bootldr::task_handle<> echo(r), upper(r), uptime(r);
  if (!echo.spawn(echo_task(echo_sock)) || !upper.spawn(upper_task(upper_sock)) ||
      !uptime.spawn(uptime_task(uptime_sock, now_ms())))
    return 1;

  // Every round: report, then sleep until a frame arrives (or 5 ms) instead of spinning.
  reporter rep{net};
  const reloco::c_fd wire = drv.fd.borrow();
  bootldr::reactor::poller each_round;
  each_round.on_poll([&r, &rep, wire](const bootldr::reactor::poller &) noexcept {
    report(rep);
    (void)demo::readable(wire, 5);
    if (demo::signal_flags::raised(SIGINT) || demo::signal_flags::raised(SIGTERM))
      r.stop();
  });
  each_round.start(r);

  for (const int sig : {SIGINT, SIGTERM})
    (void)demo::signal_flags::watch(sig);
  logger.info("{}: {}.{}.{}.{}, UDP echo/upper-case/uptime on ports {}/{}/{}", tap_name, ip.octets[0], ip.octets[1],
              ip.octets[2], ip.octets[3], port, port + 1, port + 2);
  logger.flush();

  (void)r.run();
  logger.info("bye");
  logger.flush();
  return 0; // net, eth, nic and then drv (closing the TAP) go in that order
}

#else

int main() { return 0; }

#endif
