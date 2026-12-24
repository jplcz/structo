// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linux demo of bootldr::debug_menu: the terminal you run it in becomes the "UART". Like a bootloader, it
// waits two seconds for the space bar before showing the menu. Up/Down/Enter or the hotkeys select items,
// `q` leaves a menu.
//
//   debug_menu_linux_demo

#include <structo/bootldr/debug_menu.hpp>

#if RELOCO_HAS_COROUTINES

#include "posix_console.hpp"

#include <utility>

using namespace structo;
using namespace structo::bootldr;
using demo::tty_uart;

namespace {

// Shows the reactor clock; `ctx` is unused here.
reloco::local_task<void> item_uptime(menu_context &c) noexcept {
  (void)c.print("uptime: {} ms\n", now_ms(c.io()));
  co_return;
}

// A slow item: counts down on the reactor clock; other tasks would keep running meanwhile.
reloco::local_task<void> item_countdown(menu_context &c) noexcept {
  for (int i = 3; i > 0; --i) {
    (void)c.print("{}...\n", i);
    co_await co_await reloco::io::sleep_for(c.io(), reloco::duration::from_millis(500));
  }
  (void)c.write("liftoff\n");
}

// An interactive item: reads keys itself until Enter.
reloco::local_task<void> item_keys(menu_context &c) noexcept {
  (void)c.write("press keys, Enter to finish\n");
  for (;;) {
    auto k = co_await c.read_key();
    if (!k)
      co_await reloco::unexpected(k.error());
    if (k->code == key_code::enter)
      co_return;
    if (k->code == key_code::character)
      (void)c.print("char '{}'\n", k->ch);
    else
      (void)c.print("key code {}\n", static_cast<int>(k->code));
  }
}

// Failing item: the menu prints the error and waits for a key.
reloco::local_task<void> item_fail(menu_context &) noexcept {
  co_await reloco::unexpected(reloco::error::unsupported_operation);
}

// Submenu item: runs the nested debug_menu it is bound to until the user presses `q` in it.
reloco::local_task<void> item_submenu(const debug_menu &sub, menu_context &c) noexcept {
  (void)co_await debug_menu::run(sub, c.uart());
}

struct outcome {
  bool done = false;
};

// Boot flow: enter the menu only if the space bar is pressed within two seconds.
reloco::local_task<void> boot_task(const reactor &r, tty_uart &uart, debug_menu &menu, outcome &out) noexcept {
  (void)hw::uart_ref(uart).write_string("Press SPACE within 2 s for the debug menu...\n");
  auto pressed = co_await wait_for_key(r, hw::uart_ref(uart), 2000, ' ');
  if (pressed && *pressed)
    (void)co_await debug_menu::run(menu, hw::uart_ref(uart));
  else
    (void)hw::uart_ref(uart).write_string("booting...\n");
  out.done = true;
}

} // namespace

int main() {
  reactor r;
  if (!r.open())
    return 1;

  auto terminal = demo::raw_terminal::enable(); // the terminal's mode comes back as it goes
  if (!terminal) {
    (void)reloco::c_fd::err().write_all("stdin must be a terminal\n");
    return 1;
  }

  // Items before the menus that link them (a menu borrows its items); the console is lent to each run.
  tty_uart uart;
  menu_item t1{"Uptime again", "same handler in the submenu", item_uptime};
  debug_menu tools{r, "Tools"};
  (void)tools.add(t1); // before `sub` borrows the submenu
  menu_item uptime{"Uptime", "show the reactor clock", item_uptime};
  menu_item countdown{"Countdown", "slow item using sleep_for", item_countdown};
  menu_item keys{"Keys", "interactive key reader", item_keys};
  menu_item fail{"Failing item", "returns an error", item_fail};
  menu_item sub = menu_item::bind<&item_submenu>("Tools...", "open a submenu", std::as_const(tools));
  debug_menu menu{r, "structo debug menu"};
  (void)menu.add(uptime);
  (void)menu.add(countdown);
  (void)menu.add(keys);
  (void)menu.add(fail);
  (void)menu.add(sub);

  outcome out;
  reactor::poller wait_for_input;
  wait_for_input.on_poll([](const reactor::poller &) noexcept { demo::wait_for_stdin(20); });
  wait_for_input.start(r);
  if (reloco::io::spawn(r, boot_task(r, uart, menu, out), [&wait_for_input](reloco::result<void> &&) noexcept {
        (void)wait_for_input.stop(); // nothing left to wait for: run() returns
      }))
    (void)r.run();
  return 0;
}

#else

int main() { return 0; }

#endif
