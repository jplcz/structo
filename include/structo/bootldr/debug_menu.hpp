// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file debug_menu.hpp
 * @brief `structo::bootldr::debug_menu`: a full-screen, keyboard-driven debug menu for the bootloader,
 * running over a `hw::uart_ref` (VT100/ANSI terminal) as a task on the boot loader's reactor. C++20 only.
 *
 * The client registers `menu_item`s (like `shell_command`s: intrusive, owned by the client, no allocation).
 * The menu draws the list, the user moves with Up/Down/Home/End and runs an item with Enter or its hotkey
 * (1-9, then a-z; `q` is reserved). `q` or Ctrl-C leaves the menu. An item is a coroutine, so it can
 * `co_await` a TFTP download, a timer or the editor while the rest of the bootloader keeps running; when it
 * returns, the menu waits for a key and redraws. A menu item can run another `debug_menu` (a submenu) by
 * awaiting `debug_menu::run(sub, ctx.uart())`.
 *
 * The menu does not keep the console: it is lent to each run (`run(menu, uart)`, `start(uart)`), and items reach
 * it through `menu_context::uart()`, so boot code, menus and submenus take turns on one UART.
 *
 * `wait_for_key()` is the usual way to enter the menu from boot: wait a moment for a key and only then
 * show the menu.
 *
 * ```cpp
 * // An item handler: a noexcept coroutine taking the menu_context.
 * // `ctx.ctx()` is the pointer given at registration; `ctx.print()` formats with microfmt ("{}", "{:x}").
 * static reloco::local_task<void> item_regs(structo::bootldr::menu_context &ctx) noexcept {
 *   (void)ctx.print("SCTLR_EL1 = {:#x}\n", read_sctlr());
 *   co_return; // the menu then asks "press any key" and redraws
 * }
 *
 * structo::bootldr::debug_menu menu{r, "Bootloader debug"}; // reactor, title (must outlive it)
 * structo::bootldr::menu_item regs{"Registers", "dump CPU registers", item_regs}; // label, one-line help, handler
 * (void)menu.add(regs);                       // must outlive its registration
 *
 * // Enter the menu only if a key is pressed within 2 seconds of boot.
 * // 0 accepts any key; pass e.g. ' ' to require the space bar.
 * if (co_await co_await structo::bootldr::wait_for_key(r, uart, 2000, 0))
 *   co_await debug_menu::run(menu, uart);     // or (void)menu.start(uart) to run it as its own task
 * ```
 */

#include <structo/bootldr/reactor.hpp>
#include <structo/bootldr/text_editor.hpp>
#include <structo/hw/uart_ref.hpp>

#include <reloco/coroutine.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/pin_list.hpp>
#include <reloco/ptr.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ptr.hpp>

#include <microfmt/formatters/reloco.hpp> // formats reloco::error by name
#include <microfmt/microfmt.hpp>

#include <cstddef>
#include <cstdint>

#if RELOCO_HAS_COROUTINES

namespace structo::bootldr {

class debug_menu;
class menu_context;

/**
 * @brief One entry of a `debug_menu`; owned by the client. Registering links it into the menu (no
 * allocation); destroying it or the menu unlinks it. `label` and `help` are not copied and must outlive it.
 * Do not remove or destroy an item while its handler runs.
 */
class RELOCO_POINTER menu_item {
public:
  /** @brief Handler coroutine. Fail with `co_await reloco::unexpected(err)` to make the menu print the error. */
  using handler_fn = reloco::local_task<void> (*)(menu_context &) noexcept;

  /** @param label text shown in the list. @param help one-line description shown after it. @param ctx returned by
   * `menu_context::ctx()`. */
  menu_item(reloco::string_view label RELOCO_LIFETIMEBOUND, reloco::string_view help RELOCO_LIFETIMEBOUND,
            handler_fn handler, void *ctx RELOCO_LIFETIMEBOUND = nullptr) noexcept
      : label_(label), help_(help), handler_(handler), ctx_(ctx) {}
  menu_item(const menu_item &) = delete;
  menu_item &operator=(const menu_item &) = delete;
  ~menu_item() = default; // the hook unlinks it

  /**
   * @brief An item whose handler gets @p target back typed: `Handler` is
   * `reloco::local_task<void> (*)(T &, menu_context &) noexcept` (`T` may be const). The item borrows @p target (as
   * `shell_command::bind` does); `ctx.ctx()` is its address.
   */
  template <auto Handler, typename T>
  [[nodiscard]] static menu_item bind(reloco::string_view label RELOCO_LIFETIMEBOUND,
                                      reloco::string_view help RELOCO_LIFETIMEBOUND,
                                      T &target RELOCO_LIFETIMEBOUND) noexcept {
    return menu_item(label, help, &trampoline<Handler, T>,
                     reloco::ptr::cast<void>(reloco::ptr::cast_mut(reloco::ptr::from_ref(target))));
  }

  [[nodiscard]] reloco::string_view label() const & noexcept RELOCO_LIFETIMEBOUND { return label_; }

  [[nodiscard]] reloco::string_view label() const && = delete;
  [[nodiscard]] reloco::string_view help() const & noexcept RELOCO_LIFETIMEBOUND { return help_; }

  [[nodiscard]] reloco::string_view help() const && = delete;
  [[nodiscard]] bool registered() const noexcept { return hook_.linked(); }

private:
  friend class debug_menu;

  template <auto Handler, typename T>
  RELOCO_CORO_WRAPPER static reloco::local_task<void> trampoline(menu_context &c RELOCO_LIFETIMEBOUND) noexcept;

  reloco::pin_list_hook hook_;
  reloco::string_view label_;
  reloco::string_view help_;
  handler_fn handler_{};
  void *ctx_{};
};

/**
 * @brief Waits up to `timeout_ms` for a byte on `uart`. Resolves to `true` as soon as `key` (or any byte
 * when `key == 0`) arrives, `false` on timeout. Other bytes are discarded while waiting. Fails with the UART's
 * error.
 */
[[nodiscard]] inline reloco::local_task<bool> wait_for_key(const reactor &r, hw::uart_ref uart,
                                                           std::uint64_t timeout_ms, char key = 0) noexcept {
  const std::uint64_t deadline = reloco::saturating_sum(now_ms(r), timeout_ms);
  for (;;) {
    auto ready = uart.rx_ready();
    if (!ready)
      co_await reloco::unexpected(ready.error());
    if (!*ready) {
      if (now_ms(r) >= deadline)
        co_return false;
      co_await reloco::io::schedule(r);
      continue;
    }
    auto got = uart.try_get_byte();
    if (!got) {
      if (got.error() == reloco::error::try_again)
        continue;
      co_await reloco::unexpected(got.error());
    }
    if (key == 0 || *got == static_cast<std::uint8_t>(key))
      co_return true;
  }
}

/** @brief The interactive menu. Owned by the client; `start()` spawns it as a task, the destructor stops it. */
class debug_menu {
public:
  /** @param title shown on the first line; must outlive the menu. */
  debug_menu(const reactor &r RELOCO_LIFETIMEBOUND,
             reloco::string_view title RELOCO_LIFETIMEBOUND = "Debug menu") noexcept
      : io_(&r), title_(title), task_(r) {}
  debug_menu(const debug_menu &) = delete;
  debug_menu &operator=(const debug_menu &) = delete;
  ~debug_menu() { stop(); } // then the list unlinks the items still on it

  /** @brief The reactor the menu and its items run on. */
  [[nodiscard]] const reactor &io() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("io_ was bound from the reactor the constructor borrows (RELOCO_LIFETIMEBOUND)") { return *io_; }
  }

  [[nodiscard]] const reactor &io() const && = delete;
  [[nodiscard]] std::size_t size() const noexcept {
    std::size_t n = 0;
    for (reloco::optional<menu_item &> i = items_.front(); i; i = items_.next(*i))
      ++n;
    return n;
  }

  /**
   * @brief Registers `item` at the end of the list. `error::invalid_state` if it is already registered
   * (here or elsewhere), `error::invalid_argument` for an empty label.
   */
  [[nodiscard]] reloco::result<void> add(const menu_item &item) const noexcept {
    if (item.registered())
      return reloco::unexpected(reloco::error::invalid_state);
    if (item.label_.empty())
      return reloco::unexpected(reloco::error::invalid_argument);
    items_.push_back(item); // no borrow: the item unlinks itself as it goes
    return {};
  }

  /** @brief Unregisters `item` (no-op if it is not registered here). */
  void remove(const menu_item &item) const noexcept {
    if (items_.contains(item))
      items_.remove(item);
  }

  /** @brief Spawns the menu as a task on `uart`, which it holds until the task ends. `error::invalid_state` if
   * already running. */
  [[nodiscard]] reloco::result<void> start(hw::uart_ref uart RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    if (task_.running())
      return reloco::unexpected(reloco::error::invalid_state);
    // The menu is pinned (no moves) and its destructor ends the task before its other members go.
    reloco::optional<const debug_menu &> self;
    RELOCO_UNSAFE("a pinned owner of its task: the task handle ends it before the menu's other members go") {
      self = reloco::unsafe_unbound(reloco::optional<const debug_menu &>(*this));
    }
    return task_.spawn(run_task(*self, uart));
  }

  /** @brief Ends the menu task at once (an item that is currently running is destroyed with it). Not from inside
   * an item. */
  void stop() noexcept { task_.abort_now(); }

  [[nodiscard]] bool running() const noexcept { return task_.running(); }

  /**
   * @brief Runs the menu on `uart` until the user quits (`q`/Ctrl-C), for awaiting from another task (boot code,
   * a parent menu's item with `ctx.uart()`). Fails with the UART's error. Do not run the same menu twice at once.
   */
  [[nodiscard]] static reloco::local_task<void> run(const debug_menu &m, hw::uart_ref uart) noexcept {
    key_decoder dec;
    std::size_t sel = 0;
    bool redraw = true;
    for (;;) {
      if (redraw) {
        if (auto r = m.render(uart, sel); !r)
          co_await reloco::unexpected(r.error());
        redraw = false;
      }
      auto k = co_await read_key(m.io(), uart, dec);
      if (!k)
        co_await reloco::unexpected(k.error());
      const key_event ev = *k;

      const std::size_t count = m.size(); // items may come and go while one runs
      std::size_t run_idx = count;        // != count means "run this item"
      switch (ev.code) {
      case key_code::up:
        if (count != 0)
          sel = sel == 0 ? count - 1 : sel - 1;
        redraw = true;
        break;
      case key_code::down:
        if (count != 0)
          sel = sel + 1 >= count ? 0 : sel + 1;
        redraw = true;
        break;
      case key_code::home:
      case key_code::page_up:
        sel = 0;
        redraw = true;
        break;
      case key_code::end:
      case key_code::page_down:
        sel = count == 0 ? 0 : count - 1;
        redraw = true;
        break;
      case key_code::redraw:
        redraw = true;
        break;
      case key_code::enter:
        if (count != 0)
          run_idx = sel;
        break;
      case key_code::character: {
        if (ev.ch == 'q' || ev.ch == 'Q') {
          (void)uart.write_string("\x1b[0m\x1b[2J\x1b[H\x1b[?25h");
          co_return;
        }
        for (std::size_t i = 0; i < count; ++i) {
          if (hotkey(i) == ev.ch) {
            sel = i;
            run_idx = i;
            break;
          }
        }
        break;
      }
      case key_code::cancel: // Ctrl-C (mapped by read_key) or Ctrl-X
        (void)uart.write_string("\x1b[0m\x1b[2J\x1b[H\x1b[?25h");
        co_return;
      case key_code::none:
      case key_code::tab:
      case key_code::backspace:
      case key_code::del:
      case key_code::left:
      case key_code::right:
      case key_code::save:
      case key_code::kill_line:
      default:
        break;
      }

      if (run_idx != count) {
        co_await co_await run_item(m, uart, run_idx, dec);
        redraw = true;
      }
    }
  }

private:
  friend class menu_context;

  // Ctrl-C is not a `key_code`; report it as `cancel`.
  static reloco::local_task<key_event> read_key(const reactor &r, hw::uart_ref uart, key_decoder &dec) noexcept {
    for (;;) {
      auto ready = uart.rx_ready();
      if (!ready)
        co_await reloco::unexpected(ready.error());
      if (!*ready) {
        co_await reloco::io::schedule(r);
        continue;
      }
      auto got = uart.try_get_byte();
      if (!got) {
        if (got.error() == reloco::error::try_again)
          continue;
        co_await reloco::unexpected(got.error());
      }
      if (*got == 0x03)
        co_return key_event{key_code::cancel, 0};
      const key_event ev = dec.feed(*got);
      if (ev.code != key_code::none)
        co_return ev;
    }
  }

  // Item `i`'s hotkey: '1'..'9', then 'a'..'z' without 'q'; 0 beyond that.
  static char hotkey(std::size_t i) noexcept {
    if (i < 9)
      return static_cast<char>('1' + i);
    char c = static_cast<char>('a' + (i - 9));
    if (i - 9 >= 16) // skip 'q'
      c = static_cast<char>(c + 1);
    return (c >= 'a' && c <= 'z') ? c : char{0};
  }

  [[nodiscard]] reloco::optional<const menu_item &> nth(std::size_t n) const & noexcept RELOCO_LIFETIMEBOUND {
    for (reloco::optional<menu_item &> i = items_.front(); i; i = items_.next(*i))
      if (n-- == 0)
        return *i;
    return reloco::nullopt;
  }

  [[nodiscard]] reloco::result<void> render(hw::uart_ref uart, std::size_t sel) const noexcept {
    if (const auto r = uart.write_string("\x1b[0m\x1b[2J\x1b[H\x1b[?25l"); !r)
      return r;
    if (const auto r = print(uart, "\x1b[1m{}\x1b[0m\n", title_); !r)
      return r;
    if (const auto r = write(uart, "------------------------------\n"); !r)
      return r;
    std::size_t idx = 0;
    for (reloco::optional<menu_item &> i = items_.front(); i; i = items_.next(*i)) {
      const menu_item &it = *i;
      const char hk = hotkey(idx);
      const bool selected = idx == sel;
      if (selected)
        (void)write(uart, "\x1b[7m");
      const auto r = print(uart, " {} {}  {}\x1b[0m\n", hk != 0 ? hk : ' ', it.label_, it.help_);
      if (!r)
        return r;
      ++idx;
    }
    return write(uart, "\nUp/Down select, Enter run, hotkey run, q quit\n");
  }

  // Runs one item, then waits for a key so its output stays on screen.
  // Defined after menu_context, which it needs complete.
  static inline reloco::local_task<void> run_item(const debug_menu &m, hw::uart_ref uart, std::size_t idx,
                                                  key_decoder &dec) noexcept;

  static reloco::local_task<void> run_task(const debug_menu &m, hw::uart_ref uart) noexcept {
    co_await co_await run(m, uart);
  }

  [[nodiscard]] static reloco::result<void> write(hw::uart_ref uart, reloco::string_view text) noexcept {
    return uart.write_string(text);
  }

  template <std::size_t PrintMax = 128, typename... Args>
  [[nodiscard]] static reloco::result<void> print(hw::uart_ref uart, microfmt::string_view fmt,
                                                  const Args &...args) noexcept {
    const auto text = microfmt::format<PrintMax>(fmt, args...);
    return uart.write_string(text.view());
  }

  reloco::value_ptr<const reactor> io_;
  reloco::string_view title_;
  reloco::pin_list<menu_item, &menu_item::hook_> items_;
  task_handle<> task_; // last: destroyed first, so the task ends before the state it uses
};

/** @brief What an item handler receives: console output, key input and its registration context. */
class RELOCO_POINTER menu_context {
public:
  menu_context(const debug_menu &m RELOCO_LIFETIMEBOUND, hw::uart_ref uart RELOCO_LIFETIMEBOUND,
               key_decoder &dec RELOCO_LIFETIMEBOUND, void *ctx RELOCO_LIFETIMEBOUND) noexcept
      : menu_(m), uart_(uart), dec_(dec), ctx_(ctx) {}

  [[nodiscard]] const debug_menu &menu() const noexcept { return menu_; }
  [[nodiscard]] const reactor &io() const noexcept { return menu_.io(); }
  /** @brief The pointer given to the `menu_item` constructor. */
  [[nodiscard]] void *ctx() const & noexcept RELOCO_LIFETIMEBOUND { return ctx_; }

  [[nodiscard]] void *ctx() const && = delete;
  /** @brief The console the menu runs on, lent to the item (for a submenu: `debug_menu::run(sub, ctx.uart())`). */
  [[nodiscard]] hw::uart_ref uart() const & noexcept RELOCO_LIFETIMEBOUND { return uart_; }

  [[nodiscard]] hw::uart_ref uart() const && = delete;

  /** @brief Writes text to the console (`'\n'` becomes `"\r\n"`). */
  [[nodiscard]] reloco::result<void> write(reloco::string_view text) const noexcept {
    return debug_menu::write(uart_, text);
  }
  /** @brief Formats with microfmt and writes the result; output beyond `PrintMax` characters is truncated. */
  template <std::size_t PrintMax = 128, typename... Args>
  [[nodiscard]] reloco::result<void> print(microfmt::string_view fmt, const Args &...args) const noexcept {
    return debug_menu::template print<PrintMax>(uart_, fmt, args...);
  }

  /** @brief Waits for the next key (Ctrl-C arrives as `key_code::cancel`); other tasks run meanwhile. */
  RELOCO_CORO_WRAPPER [[nodiscard]] reloco::local_task<key_event> read_key() noexcept {
    return debug_menu::read_key(menu_.io(), uart_, dec_);
  }

private:
  const debug_menu &menu_;
  hw::uart_ref uart_;
  key_decoder &dec_;
  void *ctx_{};
};

template <auto Handler, typename T>
RELOCO_CORO_WRAPPER reloco::local_task<void> menu_item::trampoline(menu_context &c RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("only bind registers this trampoline, beside the address of a T the item borrows") {
    return Handler(*static_cast<T *>(c.ctx()), c);
  }
}

inline reloco::local_task<void> debug_menu::run_item(const debug_menu &m, hw::uart_ref uart, std::size_t idx,
                                                     key_decoder &dec) noexcept {
  const reloco::optional<const menu_item &> it = m.nth(idx);
  if (!it)
    co_return;
  // Read before it runs: the handler may unregister or destroy its item.
  const menu_item::handler_fn handler = it->handler_;
  void *const item_ctx = it->ctx_;
  (void)write(uart, "\x1b[0m\x1b[2J\x1b[H\x1b[?25h");
  (void)print(uart, "== {} ==\n\n", it->label_);
  menu_context ctx{m, uart, dec, item_ctx};
  auto r = co_await handler(ctx);
  if (!r)
    (void)print(uart, "\nerror: {}\n", r.error());
  (void)write(uart, "\n[press any key to return]");
  auto k = co_await read_key(m.io(), uart, dec);
  if (!k)
    co_await reloco::unexpected(k.error());
}

} // namespace structo::bootldr

#endif // RELOCO_HAS_COROUTINES
