// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linux demo of the bootloader shell: the terminal you run it in becomes the "UART". It registers the generic
// command set (help, set, function, md, mw, source, ...) plus `exit`, and exposes a 256-byte scratch buffer
// whose address is in `$buf`, so memory commands are safe to try:
//
//   shell_linux_demo
//   > mw $buf 0x11223344
//   > md $buf 16
//   > set n 5
//   > echo $((n * 4)) $((align_up(n, 8)))
//   > function twice 'echo $1; echo $1'
//   > twice hi
//   > exit

#include <structo/bootldr/shell.hpp>
#include <structo/bootldr/shell_commands.hpp>

#if RELOCO_HAS_COROUTINES

#include "posix_console.hpp"

#include <atomic>

#include <microfmt/microfmt.hpp>
#include <reloco/array.hpp>
#include <reloco/ptr.hpp>

using namespace structo;
using namespace structo::bootldr;

namespace {

// Set by "exit" and "reset": the poller stops the reactor (a Sync static, as Rust's AtomicBool).
std::atomic<bool> quit{false};

reloco::local_task<void> exit_cmd(command_call &) noexcept {
  quit = true;
  co_return;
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

  // Commands before the shell they are lent to: the shell borrows them, so they outlive it.
  auto quit_demo = []() noexcept { quit = true; }; // "reset" just quits the demo
  generic_commands_hooks hooks;
  hooks.reset = quit_demo;
  generic_commands cmds{hooks};
  shell_command exit_command{"exit", "exit: leave the demo", exit_cmd};

  demo::tty_uart uart;
  shell sh{r, hw::uart_ref(uart)};
  (void)cmds.add_all(sh);
  (void)sh.add(exit_command);

  // A scratch buffer for md/mw/fill, named by its address.
  alignas(8) reloco::array<std::uint8_t, 256> scratch{};
  microfmt::c_string_sink<24> addr;
  microfmt::format_to(addr.as_sink(), "{:#x}", reloco::ptr::expose_provenance(scratch.data()));
  (void)sh.context().set("buf", addr.view());

  // The shell holds the console: write through it.
  (void)sh.write("structo shell demo; 'help' lists commands, $buf is a scratch buffer\n");
  reactor::poller wait_for_input;
  wait_for_input.on_poll([&r](const reactor::poller &) noexcept {
    demo::wait_for_stdin(20);
    if (quit)
      r.stop(); // "exit" or "reset"
  });
  wait_for_input.start(r);
  if (sh.start())
    (void)r.run();
  return 0;
}

#else

int main() { return 0; }

#endif
