<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Bootloader debug menu

`structo/bootldr/debug_menu.hpp` (C++20) is a full-screen, keyboard-driven menu over a `hw::uart_ref`
(VT100/ANSI terminal) that runs as a task on the boot loader's reactor. Items are coroutines, so they can
await timers, downloads or the editor while the rest of the bootloader keeps running.

```cpp
// A handler: noexcept coroutine receiving the menu_context.
// ctx.ctx() is the pointer given to the menu_item; ctx.print() formats with microfmt.
static reloco::local_task<void> item_regs(structo::bootldr::menu_context &ctx) noexcept {
  (void)ctx.print("SCTLR_EL1 = {:#x}\n", read_sctlr());
  co_return; // an error here (co_await reloco::unexpected(e)) is printed by the menu
}

// label, one-line help, handler; owned by you, unlinks itself when destroyed. Declared before the menu, which
// borrows it once added.
structo::bootldr::menu_item regs{"Registers", "dump CPU registers", item_regs};
// reactor, title (the title must outlive the menu). The console is lent to each run.
structo::bootldr::debug_menu menu{r, "Bootloader debug"};
(void)menu.add(regs);

// Enter only if SPACE is pressed within 2 s of boot; key 0 = any key.
auto pressed = co_await structo::bootldr::wait_for_key(r, uart, 2000, ' ');
if (pressed && *pressed)
  (void)co_await structo::bootldr::debug_menu::run(menu, uart); // or menu.start(uart) to run it as a task
```

Keys: Up/Down/Home/End select, Enter runs the selected item, hotkeys `1`-`9` then `a`-`z` (without `q`)
run an item directly, `q` or Ctrl-C leaves. After an item returns the menu prints any error, waits for a
key and redraws. A submenu is an item that awaits `debug_menu::run(sub, ctx.uart())`: the menu does not keep the
console, it lends it to each run and to its items (`menu_context::uart()`), so boot code, menus and submenus take
turns on one UART.

See `examples/debug_menu_linux_demo.cpp` and `tests/test_debug_menu.cpp`.
