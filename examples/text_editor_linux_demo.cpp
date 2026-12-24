// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linux demo of bootldr::edit_text: the terminal you run it in becomes the "UART" and the editor
// runs as a task on the reactor. Ctrl-S saves, Ctrl-X cancels; the resulting text is printed on exit.
//
//   text_editor_linux_demo [FILE]     (FILE is only read, never written)

#include <structo/bootldr/text_editor.hpp>

#include <reloco/string.hpp>

#if RELOCO_HAS_COROUTINES

#include "posix_console.hpp"

#include <microfmt/formatters/reloco.hpp> // formats reloco::error by name
#include <microfmt/microfmt.hpp>
#include <microfmt/sinks/stdio.hpp>
#include <reloco/array.hpp>
#include <reloco/c_fd.hpp>
#include <reloco/c_file.hpp>
#include <reloco/command_line.hpp>

using namespace structo;
using demo::tty_uart;

namespace {

struct outcome {
  bool done = false;
  bool saved = false;
};

// Wraps edit_text so main can see when the editor has finished.
reloco::local_task<void> editor_task(const bootldr::reactor &io, tty_uart &uart, reloco::string &text,
                                     outcome &out) noexcept {
  auto r = co_await bootldr::edit_text(io, hw::uart_ref(uart), text);
  out.saved = r && *r;
  out.done = true;
}

} // namespace

namespace {

// Reads the file at @p path into @p text (Rust's fs::read_to_string, without the UTF-8 check).
reloco::result<void> read_file(reloco::string_view path, reloco::string &text) noexcept {
  auto name = reloco::string::try_allocate(reloco::default_allocator(), path);
  if (!name)
    return reloco::unexpected(name.error());
  auto file = reloco::owned_c_fd::open(*name, reloco::fd_open_options::read_only());
  if (!file)
    return reloco::unexpected(file.error());
  reloco::array<char, 256> chunk{};
  for (;;) {
    auto n = file->borrow().read(chunk.as_span().as_writable_bytes());
    if (!n)
      return reloco::unexpected(n.error());
    if (*n == 0)
      return {};
    if (auto r = text.try_append(reloco::string_view(chunk.as_span().first(*n))); !r)
      return r;
  }
}

} // namespace

int main(int argc, char **argv) {
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }

  bootldr::reactor r;
  if (!r.open())
    return 1;

  reloco::string text(reloco::default_allocator());
  if (const auto path = args.positional(0)) {
    if (auto loaded = read_file(*path, text); !loaded) {
      microfmt::println(reloco::c_file::err(), "{}: {}", *path, loaded.error());
      return 1;
    }
  } else {
    (void)text.try_assign("Welcome to the structo text editor demo.\nCtrl-S saves, Ctrl-X cancels.\n");
  }

  outcome out;
  {
    auto terminal = demo::raw_terminal::enable(); // the terminal's mode comes back as it goes, before the summary
    if (!terminal) {
      microfmt::println(reloco::c_file::err(), "stdin must be a terminal");
      return 1;
    }
    tty_uart uart;
    bootldr::reactor::poller wait_for_input;
    wait_for_input.on_poll([](const bootldr::reactor::poller &) noexcept { demo::wait_for_stdin(20); });
    wait_for_input.start(r);
    if (!reloco::io::spawn(r, editor_task(r, uart, text, out), [&wait_for_input](reloco::result<void> &&) noexcept {
          (void)wait_for_input.stop(); // nothing left to wait for: run() returns
        }))
      return 1;
    (void)r.run();
  }
  microfmt::print("\x1b[2J\x1b[H{}; {} bytes:\n{}", out.saved ? "saved" : "cancelled", text.size(), text.view());
  return 0;
}

#else

int main() { return 0; }

#endif
