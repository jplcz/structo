// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The I2C and SPI drivers on QEMU: finds the board's EEPROM or flash, reads what run.sh has put there, and writes what
// run.sh looks for afterwards.

#include "board.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

extern "C" {
void kernel_main();
#if defined(BOARD_q35)
void trap(unsigned long kind, void *) {
  rt::print("\nunexpected exception ");
  rt::print_hex(kind);
  platform::exit(101);
}
void second_main() {}
#endif
}

namespace {

using namespace structo;

int failures = 0;
bool check(bool ok, const char *what) {
  rt::print(ok ? "  ok    " : "  FAIL  ");
  rt::print(what);
  rt::print("\n");
  failures += ok ? 0 : 1;
  return ok;
}

[[maybe_unused]] constexpr reloco::string_view from_host = "made by the host", from_guest = "made by the guest";

bool same(reloco::span<const std::byte> got, reloco::string_view wanted) {
  for (std::size_t i = 0; i < wanted.size(); ++i)
    if (got[i] != static_cast<std::byte>(wanted[i]))
      return false;
  return true;
}
bool all_ones(reloco::span<const std::byte> got) {
  for (const std::byte b : got)
    if (b != std::byte{0xFF})
      return false;
  return true;
}
reloco::array<std::byte, 17> guest_bytes() {
  reloco::array<std::byte, 17> out{};
  for (std::size_t i = 0; i < out.size(); ++i)
    out[i] = static_cast<std::byte>(from_guest[i]);
  return out;
}

#if defined(BOARD_HAS_FLASH)

void test() {
  auto flash = hw::spi_nor<board::env>::try_probe(board::spi(), board::clock, board::flash_options());
  if (!check(flash.has_value(), "finds the flash"))
    return;
  check(flash->id() == board::flash_id, "with the ID it should have");
  const auto g = flash->geometry();
  check(g.sector_size == board::sector_size && g.sector_size * g.sector_count == board::flash_size,
        "and the right size and sectors");
  reloco::array<std::byte, 32> got{};
  check(flash->read(board::flash_size - 256, got) && same(got, from_host), "reads what the host wrote");

  const auto data = guest_bytes();
  const std::size_t at = board::flash_size / 2 + 0x10F8; // over the end of a page
  const std::size_t sector = at / board::sector_size;
  check(flash->program(sector * board::sector_size, data).has_value() &&
            flash->program((sector + 1) * board::sector_size - 17, data).has_value(),
        "programs the beginning and the end of a sector");
  check(flash->erase(sector).has_value(), "erases it");
  check(flash->read(sector * board::sector_size, got) && all_ones(got) &&
            flash->read((sector + 1) * board::sector_size - 32, got) && all_ones(got),
        "which leaves ones");
  check(flash->program(at, data).has_value() && flash->read(at, got) && same(got, from_guest),
        "programs over two pages");
  check(!flash->erase(g.sector_count) && !flash->read(board::flash_size - 31, got), "refuses what is outside");
}

#else

void test() {
  const auto found = board::i2c();
  if (!check(found.has_value(), "finds the bus"))
    return;
  const hw::i2c_ref bus = *found;
  const auto there = bus.probe(board::eeprom_address), missing = bus.probe(0x2B);
  check(there && *there, "the EEPROM answers");
  check(missing && !*missing, "an address without a device does not");

  const hw::i2c_eeprom<board::env> eeprom(bus, board::eeprom_address, board::clock, board::eeprom_options());
  reloco::array<std::byte, 48> got{};
#if !defined(BOARD_q35)
  check(eeprom.read(eeprom.size() / 2 + 32, got) && same(got, from_host), "reads what the host wrote");
#endif
  const auto data = guest_bytes();
  const std::size_t at = eeprom.size() / 2 - 5; // over the end of a page
  check(eeprom.write(at, data).has_value(), "writes over two pages");
  check(eeprom.read(at, got) && same(got, from_guest), "and reads that back");
  check(!eeprom.read(eeprom.size() - 47, got), "refuses what is outside");
#if defined(BOARD_q35)
  const hw::i2c_eeprom<board::env> other(bus, board::other_address, board::clock, board::eeprom_options());
  check(other.read(at, got) && got[0] == std::byte{0}, "the chip next to it has nothing of that");
#endif
}

#endif

} // namespace

void kernel_main() {
  test();
  rt::print(failures == 0 ? "all passed\n" : "FAILED\n");
#if defined(BOARD_HAS_FLASH)
  // QEMU writes the flash's image in the background, and does not wait for that when semihosting ends it.
  const std::uint64_t start = board::clock.now_ms();
  while (board::clock.now_ms() - start < 500) {
  }
#endif
  platform::exit(failures == 0 ? 0 : 1);
}
