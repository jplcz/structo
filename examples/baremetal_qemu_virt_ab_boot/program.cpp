// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The three programs, which differ in VERSION and in what they do with it.

#include "board.hpp"
#include "layout.hpp"

#include <reloco/array.hpp>
#include <reloco/firmware_update.hpp>
#include <reloco/signature.hpp>

extern "C" void raise() { platform::exit(1); } // libgcc's division by zero
extern "C" [[noreturn, gnu::section(".text.entry")]] void program_main(std::uintptr_t slot, std::uintptr_t confirmed);

namespace {

using slots = reloco::firmware_slots<board::flash, reloco::ed25519_verifier>;

void say(const char *text) {
  rt::print("  program ");
  rt::print(VERSION == example::first_version ? "1: " : VERSION == example::broken_version ? "2: " : "3: ");
  rt::print(text);
  rt::print("\n");
}
[[noreturn]] void restart(const char *why) {
  say(why);
  board::reset();
}
[[noreturn]] void stop(const char *why) {
  say(why);
  platform::exit(1);
}

reloco::array<std::byte, 4096> work;

/** Downloads update @p n. False if it was here before, and did not work. */
bool update(slots &to, board::flash &flash, std::size_t running, std::size_t n) {
  const std::size_t from = example::download(flash.geometry().sector_size, n);
  reloco::firmware_header header{};
  if (!flash.read(from, header.as_span()))
    stop("FAIL, the download cannot be read");

  // Somebody changes the version of an old program.
  header[11] ^= std::byte{0x40};
  if (const auto r = to.begin(running, header); r || r.error() != reloco::error::security_violation)
    stop("FAIL, a forged header was taken");
  header[11] ^= std::byte{0x40};

  for (const bool tampered : {true, false}) {
    const auto there = to.begin(running, header);
    if (!there && there.error() == reloco::error::permission_denied)
      return false;
    if (!there)
      stop("FAIL, the update was refused");
    std::size_t at = from + example::image_offset + *there;
    while (to.missing() != 0) {
      const auto piece = work.as_span().first(to.missing() < work.size() ? to.missing() : work.size());
      if (!flash.read(at, piece))
        stop("FAIL, the download cannot be read");
      at += piece.size();
      if (tampered && to.missing() == piece.size())
        piece[0] ^= std::byte{1};
      if (!to.write(piece))
        stop("FAIL, the update cannot be written");
    }
    const auto done = to.finish(work);
    if (tampered ? done || done.error() != reloco::error::security_violation : !done)
      stop(tampered ? "FAIL, a changed program was taken" : "FAIL, the update is not whole");
  }
  return true;
}

} // namespace

void program_main(std::uintptr_t slot, std::uintptr_t confirmed) {
  const board::env env;
  auto window = board::flash_window();
  auto flash = board::flash::try_probe(structo::io_space_ref<structo::device_io_space>(window), board::flash_bus, env);
  if (!flash)
    stop("FAIL, no flash");
  if constexpr (VERSION == example::broken_version)
    restart("does not work");
  reloco::ed25519_verifier maker(example::public_key);
  slots mine(*flash, example::firmware(flash->geometry().sector_size), maker);
  if (confirmed == 0) {
    if (!mine.confirm(slot))
      stop("FAIL, cannot confirm");
    say("works");
    if constexpr (VERSION == example::last_version)
      board::reset();
  }
  if constexpr (VERSION == example::first_version) {
    for (std::size_t n = 0; n < 2; ++n) {
      if (update(mine, *flash, slot, n))
        restart("installed an update");
      say("skips an update that did not work");
    }
    stop("FAIL, no update is left");
  } else {
    const reloco::firmware_layout layout = example::firmware(flash->geometry().sector_size);
    if (!flash->erase(layout.first_sector[slot]))
      stop("FAIL, cannot erase");
    restart("destroyed itself");
  }
}
