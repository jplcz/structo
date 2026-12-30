// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A graphical terminal emulator: spawns the user's $SHELL on a pty and shows it in an SDL3 window, built only
// from the hardware abstractions:
//
//   SDL keyboard --> sdl_keyboard (input_traits) --> input_device_ref --+
//                                                                        |--> console_uart --> pty master --> $SHELL
//   SDL window <-- framebuffer_console (console_traits) <-- console_ref -+     (vt100 interpreter inside)
//
// `console_uart` is the bridge exposed as a `uart_ref`: bytes written to it are interpreted as VT100 onto the
// framebuffer console, bytes read from it are the translated keystrokes (Ctrl+letters, arrows, F-keys as ANSI
// sequences). The UI loop only shuttles bytes between that uart_ref and the pty master; shell output is read
// by a scoped reloco thread blocked in poll(2) and passed over the split halves of a reloco SPSC ring buffer.
//
// SDL scancodes of the keyboard block are USB HID usages, so they pass straight through as HID key events.
// Font: `--font NAME` or STRUCTO_FONT (terminus, terminus-bold, terminus-14, spleen, dejavu); `--list-fonts`.
// Layout is US. Window size is fixed; the pty is told its size (columns x rows) via TIOCSWINSZ.
//
// The terminal speaks an xterm-style VT100/ANSI subset (see docs/vt100.md); TERM defaults to "xterm" (so
// cursor/function keys, colors and the alternate screen work in mc, vim, htop...); override with STRUCTO_TERM.
// Window title (OSC), bell and terminal queries (cursor position, device attributes) are wired through
// `vt100_callbacks::bind`.

#include <structo/hw/console_uart.hpp>
#include <structo/hw/framebuffer_console.hpp>
#include <structo/hw/input_device_ref.hpp>
#include <structo/hypervisor/mmio_framebuffer_device.hpp>

#include "fonts/all_fonts.hpp"
#include "posix_console.hpp"
#include "sdl3_app.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <utility>

#include <microfmt/microfmt.hpp>

#include <reloco/array.hpp>
#include <reloco/atomic_ring_buffer.hpp>
#include <reloco/c_file.hpp>
#include <reloco/cell.hpp>
#include <reloco/command_line.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/scope.hpp>
#include <reloco/span.hpp>
#include <reloco/vec_deque.hpp>
#include <reloco/vector.hpp>

using namespace structo;
using structo::hw::console_cell;
using structo::hw::rgba8888;

namespace {

constexpr std::size_t window_width = 1024;
constexpr std::size_t window_height = 768;

int fail(reloco::string_view what) {
  microfmt::println(reloco::c_file::err(), "{} failed", what);
  return 1;
}

// The input backend: SDL pumps events into this queue; the input_device_ref side polls it.
// What SDL delivers, shared by the UI loop (which feeds it) and the input device (which drains it): both hold it
// by shared reference, so the queue is a ref_cell (Rust's `&RefCell<VecDeque<_>>`), the quit flag a cell.
struct sdl_events {
  explicit sdl_events(reloco::vec_deque<hw::input_event> q) noexcept : queue(std::move(q)) {}

  reloco::ref_cell<reloco::vec_deque<hw::input_event>> queue;
  reloco::cell<bool> quit{false};
  float cell_width = 8; // glyph size in pixels, set by run() from the selected font
  float cell_height = 16;

  void push(const hw::input_event &e) const {
    auto q = queue.borrow_mut();
    (void)q->try_push_back(e); // out of memory: the event is dropped, as a full hardware FIFO drops it
  }

  // Translates one event; keyboard, mouse and window-close are handled, everything else is ignored.
  void feed(const sdl3::event &ev) const {
    switch (ev.kind) {
    case sdl3::event_kind::quit:
      quit.set(true);
      break;
    case sdl3::event_kind::key_down:
    case sdl3::event_kind::key_up: {
      const auto sc = static_cast<std::uint16_t>(ev.scancode);
      if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_RGUI) { // the HID keyboard usage block (0x04..0xE7)
        const auto state = ev.kind == sdl3::event_kind::key_up ? hw::input_key_state::released
                           : ev.repeat                         ? hw::input_key_state::repeat
                                                               : hw::input_key_state::pressed;
        push(hw::make_key_event(sc, state));
        push(hw::make_sync_event());
      }
      break;
    }
    case sdl3::event_kind::mouse_motion:
      point_at(ev.x, ev.y);
      push(hw::make_sync_event());
      break;
    case sdl3::event_kind::mouse_button_down:
    case sdl3::event_kind::mouse_button_up: {
      hw::input_button button;
      switch (ev.button) {
      case SDL_BUTTON_LEFT:
        button = hw::input_button::left;
        break;
      case SDL_BUTTON_MIDDLE:
        button = hw::input_button::middle;
        break;
      case SDL_BUTTON_RIGHT:
        button = hw::input_button::right;
        break;
      default:
        return;
      }
      point_at(ev.x, ev.y);
      push(hw::make_button_event(button, ev.kind == sdl3::event_kind::mouse_button_down));
      push(hw::make_sync_event());
      break;
    }
    case sdl3::event_kind::mouse_wheel:
      if (ev.wheel_y != 0.0f) {
        point_at(ev.x, ev.y);
        // Positive = scrolled up/away from the user, one notch per event whatever its size.
        push(hw::make_rel_event(hw::input_axis::wheel, ev.wheel_y > 0 ? 1 : -1));
        push(hw::make_sync_event());
      }
      break;
    default:
      break;
    }
  }

  // Pointer positions go to the input framework in character cells (what `console_uart` reports to programs).
  void point_at(float px, float py) const {
    const auto cx = static_cast<std::int32_t>(px / cell_width);
    const auto cy = static_cast<std::int32_t>(py / cell_height);
    push(hw::make_abs_event(hw::input_axis::x, cx));
    push(hw::make_abs_event(hw::input_axis::y, cy));
  }
};

// The input device: drains the shared queue.
struct RELOCO_POINTER sdl_keyboard {
  const sdl_events &events;
};

// What the terminal reports while it interprets the shell's output: the window title, the bell, and the answers
// to queries (cursor position, device attributes) that programs read back from the terminal.
struct RELOCO_POINTER terminal_host {
  const sdl3::window &window;
  reloco::c_fd pty;

  void on_title(reloco::string_view text) noexcept { window.set_title(text); }
  void on_bell() noexcept { window.flash(); }
  void on_reply(reloco::string_view bytes) noexcept { (void)pty.write_all(bytes); }
};

// Shell output pump, on its own thread: blocks in poll(2) on the pty master and hands bytes to the UI thread
// through the ring's producer half. It posts an SDL user event after each batch so the UI loop wakes at once
// instead of sleeping a fixed interval.
struct pty_reader {
  reloco::spsc_producer<std::uint8_t> &out;
  reloco::c_fd pty;
  std::uint32_t wake_event;
  const std::atomic<bool> &stop;
  std::atomic<bool> &eof;
  std::atomic<bool> &wake_pending;

  void run() noexcept {
    while (!stop.load(std::memory_order_relaxed)) {
      auto [chunk, wrapped] = out.write_slices(1);
      (void)wrapped;
      if (chunk.empty()) { // ring full: let the UI drain it (backpressure to the shell)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        continue;
      }
      if (!demo::ready_to_read(pty, 50)) // the timeout only so that stop is noticed
        continue;
      const auto n = pty.read(chunk.as_writable_bytes());
      if (n && *n > 0) {
        out.commit(*n);
        if (!wake_pending.exchange(true))
          (void)sdl3::push_event(wake_event);
      } else if (n || (n.error() != reloco::error::try_again && n.error() != reloco::error::interrupted)) {
        break; // 0 or EIO: the shell side closed
      }
    }
    eof.store(true);
    (void)sdl3::push_event(wake_event);
  }
};

} // namespace

template <> struct structo::hw::input_traits<sdl_keyboard> {
  static input_capabilities capabilities(const sdl_keyboard &) noexcept {
    return {input_class::keyboard | input_class::tablet};
  }
  static reloco::result<bool> event_ready(sdl_keyboard &b) noexcept {
    const auto q = b.events.queue.borrow();
    return !q->empty();
  }
  static reloco::result<input_event> try_read_event(sdl_keyboard &b) noexcept {
    auto q = b.events.queue.borrow_mut();
    if (q->empty())
      return reloco::unexpected(reloco::error::try_again);
    const hw::input_event e = q->front();
    (void)q->try_pop_front();
    return e;
  }
};

namespace {

template <typename Font> int run() {
  const std::size_t cols = window_width / Font::glyph_width;
  const std::size_t rows = window_height / Font::glyph_height;

  // Spawn $SHELL on a pty sized to the text grid.
  auto shell = demo::pty_shell::spawn(static_cast<std::uint16_t>(cols), static_cast<std::uint16_t>(rows));
  if (!shell)
    return fail("forkpty");
  const reloco::c_fd master = shell->fd();

  auto sdl = sdl3::context::init(SDL_INIT_VIDEO);
  if (!sdl)
    return 1;
  auto window = sdl3::window::create(*sdl, "structo terminal", window_width, window_height);
  if (!window)
    return 1;
  auto renderer = sdl3::renderer::create(*window);
  if (!renderer)
    return 1;
  auto texture = sdl3::texture::create_streaming_rgba32(*renderer, window_width, window_height);
  if (!texture)
    return 1;

  // Pixel buffer the text console rasterizes onto, plus its shadow cell grid.
  auto fb_maker = hypervisor::mmio_framebuffer_device<rgba8888>::try_create(window_width, window_height);
  if (!fb_maker.has_value())
    return fail("framebuffer creation");
  auto fb = std::move(fb_maker.value());
  auto cells = reloco::vector<console_cell>::try_create(cols * rows);
  if (!cells || !cells->try_resize(cols * rows))
    return fail("cell grid allocation");
  auto console_maker =
      hw::framebuffer_console<rgba8888, Font>::try_create(fb.pixels(), reloco::span<console_cell>(*cells));
  if (!console_maker.has_value())
    return fail("framebuffer_console creation");
  auto console = std::move(console_maker.value());

  // The adapters: keyboard -> input_device_ref, screen -> console_ref, both bridged into one uart_ref.
  auto queue = reloco::vec_deque<hw::input_event>::try_create(64);
  if (!queue)
    return fail("input queue allocation");
  sdl_events sdl_input(std::move(*queue));
  sdl_input.cell_width = static_cast<float>(Font::glyph_width);
  sdl_input.cell_height = static_cast<float>(Font::glyph_height);
  sdl_keyboard keyboard{sdl_input};
  hw::input_device_ref input(keyboard);
  hw::console_ref screen(console);
  hw::console_uart bridge(input, screen);

  terminal_host host{*window, master};
  bridge.terminal().set_callbacks(hw::vt100_callbacks::bind(host));

  // Storage that lets full-screen programs use the alternate screen (CSI ? 1049 h/l).
  auto alt_screen = reloco::vector<console_cell>::try_create(cols * rows);
  if (!alt_screen || !alt_screen->try_resize(cols * rows))
    return fail("alternate screen allocation");
  bridge.terminal().set_alternate_screen_storage(reloco::span<console_cell>(*alt_screen));
  // Made once the bridge is set up: from here on it borrows the bridge mutably.
  const hw::uart_ref uart(bridge);

  reloco::heap_spsc_ring_buffer<std::uint8_t> pty_ring;
  if (!pty_ring.try_initialize(64 * 1024))
    return fail("ring allocation");
  auto sides = pty_ring.split();
  reloco::spsc_producer<std::uint8_t> to_ui = std::move(sides.first);
  reloco::spsc_consumer<std::uint8_t> from_shell = std::move(sides.second);
  std::atomic<bool> stop_reader{false};
  std::atomic<bool> pty_eof{false};
  std::atomic<bool> wake_pending{false};
  const std::uint32_t wake_event = sdl3::register_event();
  pty_reader reader{to_ui, master, wake_event, stop_reader, pty_eof, wake_pending};

  int status = 0;
  const auto threads = reloco::scope([&](reloco::thread_scope &s) noexcept {
    auto pump = s.spawn([&reader]() noexcept { reader.run(); });
    if (!pump) {
      status = fail("starting the pty reader thread");
      return;
    }
    while (!sdl_input.quit.get()) {
      // Sleep until input, shell output (the wake event) or ~8 ms; then handle everything pending.
      for (auto ev = sdl3::wait_event(8, wake_event); ev; ev = sdl3::poll_event(wake_event))
        sdl_input.feed(*ev);
      wake_pending.store(false);

      // Keystrokes (translated by the bridge) -> shell.
      reloco::array<std::uint8_t, 256> keys{};
      if (const auto got = uart.read_available(reloco::span<std::uint8_t>(keys)); got && *got > 0)
        (void)master.write_all(reloco::span<const std::uint8_t>(keys).first(*got).as_bytes());

      // Shell output (from the reader thread's ring) -> VT100 -> framebuffer. Bounded by a time budget per
      // frame so a flood cannot starve input and rendering.
      const std::uint64_t deadline = reloco::saturating_sum(sdl3::ticks_ns(), 10'000'000U);
      bool drained = false;
      while (sdl3::ticks_ns() < deadline) {
        auto [first, wrapped] = from_shell.read_slices(1);
        (void)wrapped;
        if (first.empty()) {
          drained = true;
          break;
        }
        (void)uart.write(first);
        const std::size_t shown = first.size();
        from_shell.consume(shown);
      }
      if (drained && pty_eof.load())
        break; // shell exited and everything it printed has been shown

      sdl3::show(*renderer, *texture, fb.pixels());
    }
    stop_reader.store(true);
  });
  if (!threads)
    return fail("the thread scope");
  return status;
}

} // namespace

int main(int argc, char **argv) {
  // Fonts are compile-time types, so the demo is instantiated once per font and `--font NAME`/`STRUCTO_FONT`
  // (default: terminus) picks one at start-up; `--list-fonts` shows them.
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }
  return structo::examples::fonts::select_font(args, [](auto tag) { return run<typename decltype(tag)::type>(); });
}
