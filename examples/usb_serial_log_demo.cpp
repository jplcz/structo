// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linux demo: a USB serial port (CDC-ACM) used as a log console. bootldr::usb_stack detects the (fake)
// device, spawns a driver coroutine, and that coroutine routes a microfmt logger to the device's UART, so
// every log message the "board" prints shows up on the host's serial terminal. The USB device is
// simulated by usb_linux_fake.hpp and bridged to a pty. For controlled test/CI/development setups only.
//
//   usb_serial_log_demo [--interval MS] [--cycle SEC]
//
//   ./usb_serial_log_demo                 # prints the pty path, e.g. /dev/pts/7
//   screen /dev/pts/7                     # (or minicom/picocom) shows the board's log lines
//
// Unplug/replug: `kill -USR1 <pid>` toggles the fake cable; `--cycle SEC` does it every SEC seconds. When the
// cable is pulled the driver coroutine notices through the device's gone_event and ends by itself; a new
// one starts on replug (the host terminal sees a fresh "console attached" banner).

#include <structo/bootldr/usb_stack.hpp>
#include <structo/hw/uart_ref.hpp>
#include <structo/usb/cdc_acm.hpp>

#include <microfmt/log/logger.hpp>

#if RELOCO_HAS_COROUTINES

#include "usb_linux_fake.hpp"

#include <csignal>
#include <microfmt/formatters/reloco.hpp> // formats reloco::error by name
#include <reloco/command_line.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/string_view.hpp>
#include <utility>

namespace {

// A microfmt log sink that writes each record to a UART as one "\r\n"-terminated line. Bytes the UART
// cannot take right now are dropped, like any console sink on a stalled link.
struct uart_log_sink_tag {};
const std::uint64_t boot_ms = usbfake::now_ms();

class uart_log_sink {
public:
  explicit uart_log_sink(structo::hw::uart_ref uart RELOCO_LIFETIMEBOUND) noexcept : uart_(uart) {}

  [[nodiscard]] microfmt::log::log_sink as_sink() noexcept RELOCO_LIFETIMEBOUND;
  void log_impl(const microfmt::log::log_msg &msg) noexcept;

private:
  structo::hw::uart_ref uart_;
};

} // namespace

// The traits must be visible before as_sink() instantiates the sink handle, hence the out-of-line members below.
template <> struct microfmt::log::log_sink_traits<uart_log_sink_tag> {
  using context_type = uart_log_sink;
  static void log(context_type &ctx, const log_msg &msg) noexcept { ctx.log_impl(msg); }
};

microfmt::log::log_sink uart_log_sink::as_sink() noexcept {
  return microfmt::log::log_sink(uart_log_sink_tag{}, *this);
}

void uart_log_sink::log_impl(const microfmt::log::log_msg &msg) noexcept {
  microfmt::buffer_sink<256> buf;
  auto out = buf.as_sink();
  // Board uptime, not wall-clock time: a bare-metal board usually has no RTC.
  const std::uint64_t up = usbfake::now_ms() - boot_ms;
  microfmt::format_to(out, "[{:6}.{:03}] [{}] [{}] {}\r\n", up / 1000, up % 1000, msg.logger_name,
                      microfmt::log::to_short_string(msg.lvl), msg.payload);
  for (char c : buf.view())
    if (!uart_.try_put_byte(static_cast<std::uint8_t>(c)))
      break;
}

using namespace structo;

namespace {

// Shared by every function here, as a Rust `static`: the sink and the logger are Sync, used through `&self`.
const microfmt::log::stdout_color_sink<512> console;
const microfmt::log::basic_logger<1, 1024> logger("usbhost", console.as_sink());

struct app_config {
  std::uint64_t interval_ms = 1000;
};

bool match_acm(const app_config &, const usb::usb_device &d) noexcept {
  return d.config().find_interface(usb::usb_class::cdc, usb::cdc::subclass_acm).has_value();
}

// Spawned by the usb_stack for every CDC-ACM device. Owns the UART and its logger; returns after the unplug.
reloco::local_task<void> console_driver(const app_config &app, const bootldr::usb_stack &stack,
                                        bootldr::usb_device_ptr dev) noexcept {
  const bootldr::reactor &io = stack.io();

  usb::cdc_acm<256, 1024> serial;
  if (auto r = co_await serial.attach(dev->device()); !r) {
    logger.error("ACM attach failed: error {}", static_cast<int>(r.error()));
    co_return;
  }
  // Lent out as two pumps and the port: the pumps move bytes between the bulk endpoints and the UART rings and
  // end when the port detaches; the log sink writes to the port.
  auto parts = serial.split();
  bootldr::task_handle<> rx(io), tx(io);
  (void)rx.spawn(parts.rx.run());
  (void)tx.spawn(parts.tx.run());

  {
    hw::uart_ref uart{parts.port};
    uart_log_sink sink{uart};
    microfmt::log::basic_local_logger<1, 512> board("board", sink.as_sink());

    board.info("console attached: {}", "structo USB serial log demo");
    const std::uint64_t start = usbfake::now_ms();
    unsigned n = 1;
    for (;; ++n) {
      const std::uint64_t up = usbfake::now_ms() - start;
      board.info("heartbeat #{}, uptime {} ms", n, up);
      if (n % 5 == 0)
        board.warn("sample warning after {} heartbeats", n);
      if (n % 7 == 0)
        board.error("sample error after {} heartbeats", n);
      board.flush();

      // Sleep for one interval, or wake early when the device is unplugged (gone_event set).
      auto woke = co_await reloco::io::with_timeout(
          io, reloco::duration::from_millis(app.interval_ms),
          [&io, &dev](const auto &sig) noexcept { return reloco::io::wait_event(io, dev->gone_event(), sig); });
      if (woke)
        break;

      // Anything the host types is discarded: this console is output-only.
      while (uart.try_get_byte()) {
      }
    }
    logger.info("USB console gone after {} heartbeats", n);
  }

  parts.port.detach(); // wakes the pumps; they must finish before `serial` is destroyed
  (void)co_await rx.join();
  (void)co_await tx.join();
}

void on_usb_event(const app_config &, bootldr::usb_event_kind kind, unsigned port,
                  reloco::optional<const bootldr::usb_attached_device &> dev, const reloco::result<void> &st) noexcept {
  switch (kind) {
  case bootldr::usb_event_kind::attached: {
    if (!dev)
      break;
    const auto &d = (*dev).device().descriptor();
    logger.info("device attached on port {}: {:04x}:{:04x}, console driver started", port, d.vendor_id, d.product_id);
    break;
  }
  case bootldr::usb_event_kind::unclaimed:
    logger.info("device attached on port {}, no driver", port);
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

// The board: the cable (plugged by SIGUSR1, the --cycle timer and once at start) and the controller's IRQ.
struct board_env {
  usbfake::hcd &hcd;
  usbfake::device &dev;
  std::uint64_t cycle_ms = 0;
  std::uint64_t next_toggle = 0;
  bool toggle = true; // the board plugs the cable on its first round (the stack holds the controller)
};

// Runs once per reactor round: services the fake controller and plays with the cable.
void service(board_env &b) noexcept {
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

int usage(reloco::string_view argv0) {
  logger.error("usage: {} [--interval MS] [--cycle SEC]", argv0);
  logger.flush();
  return 2;
}

} // namespace

int main(int argc, char **argv) {
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }
  const reloco::string_view argv0 = args.empty() ? reloco::string_view("usb_serial_log_demo") : args.program();
  app_config app;
  unsigned cycle_s = 0;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const reloco::string_view arg = args[i];
    if (arg == "--interval" && i + 1 < args.size()) {
      ++i;
      app.interval_ms = reloco::command_line::parse_integer<std::uint64_t>(args[i]).value_or(0);
    } else if (arg == "--cycle" && i + 1 < args.size()) {
      ++i;
      cycle_s = reloco::command_line::parse_integer<unsigned>(args[i]).value_or(0);
    } else {
      return usage(argv0);
    }
  }
  if (app.interval_ms == 0)
    return usage(argv0);

  auto pty = demo::pty_master::open();
  if (!pty) {
    logger.error("open pty failed: {}", pty.error());
    logger.flush();
    return 1;
  }

  // Declaration order matters: the controller and device must outlive the reactor and the stack.
  usbfake::acm_device dev{pty->fd()};
  usbfake::hcd hcd;
  hw::usb_host_controller_ref hcd_ref{hcd};

  bootldr::reactor r;
  if (!r.open())
    return 1;

  bootldr::usb_stack_config ucfg;
  ucfg.poll_ms = 20;
  ucfg.debounce_ms = 50;
  // The board (the cable and the controller's IRQ) before the stack that polls it.
  board_env env{hcd, dev, std::uint64_t{cycle_s} * 1000u, usbfake::now_ms() + std::uint64_t{cycle_s} * 1000u};
  bootldr::usb_stack stack{r, hcd_ref, ucfg};
  stack.on_event<&on_usb_event>(std::as_const(app));
  if (!stack.add_driver(bootldr::usb_driver::bind<&match_acm, &console_driver>(std::as_const(app))) ||
      !stack.poll_with([&env]() noexcept { service(env); }) || !stack.start()) {
    logger.error("cannot start the USB stack");
    logger.flush();
    return 1;
  }

  for (const int sig : {SIGINT, SIGTERM, SIGUSR1})
    (void)demo::signal_flags::watch(sig);
  logger.info("============================================================");
  logger.info(">>> NEXT STEP: run this in another terminal <<<");
  logger.info("    screen {} 115200", pty->slave());
  logger.info("    (log lines from the fake USB UART appear there)");
  logger.info("============================================================");
  logger.info("plugging the fake USB serial device (kill -USR1 {} toggles the cable)", demo::process_id());
  logger.flush();

  // Every round: sleep until the host side has data (or a few ms) instead of spinning.
  bootldr::reactor::poller each_round;
  each_round.on_poll([&r, &pty](const bootldr::reactor::poller &) noexcept {
    (void)demo::readable(pty->fd(), 5);
    if (demo::signal_flags::raised(SIGINT) || demo::signal_flags::raised(SIGTERM))
      r.stop();
  });
  each_round.start(r);
  (void)r.run();
  (void)each_round.stop();

  // Detach everything and give the driver coroutine a few rounds to clean up before the objects it uses go away.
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
