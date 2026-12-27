// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Runs on the machine that builds this: signs the programs, and makes what is in the flash of a new device.
//
//   make_flash FLASH SIZE SECTOR_SIZE FIRST BROKEN LAST

#include "layout.hpp"

#include <reloco/digest.hpp>
#include <reloco/signature.hpp>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

[[noreturn]] void fail(const std::string &why) {
  std::fprintf(stderr, "make_flash: %s\n", why.c_str());
  std::exit(1);
}

/** The header, padding, and the program in @p file. */
std::vector<char> signed_program(const std::string &file, std::uint32_t version, reloco::ed25519_signer &maker) {
  std::ifstream in(file, std::ios::binary);
  const std::vector<char> program{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  if (program.empty() || program.size() > example::download_size - example::image_offset)
    fail(file + " is missing or too large: " + std::to_string(program.size()));
  const auto digest = reloco::sha256(reloco::span<const char>(program.data(), program.size()).as_bytes());
  if (!digest)
    fail("no digest");
  const auto header = reloco::make_firmware_header(
      {example::product, version, static_cast<std::uint32_t>(program.size()), *digest}, maker);
  if (!header)
    fail("no signature");
  std::vector<char> out(example::image_offset, '\xFF');
  for (std::size_t i = 0; i < header->size(); ++i)
    out[i] = static_cast<char>((*header)[i]);
  out.insert(out.end(), program.begin(), program.end());
  return out;
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 7)
    fail("wrong arguments");
  reloco::ed25519_signer maker(example::signing_key);
  const auto key = maker.public_key();
  if (!key)
    fail("no key");
  if (*key != example::public_key) {
    for (const std::byte b : *key)
      std::fprintf(stderr, "std::byte{0x%02X}, ", std::to_integer<unsigned>(b));
    fail("\nlayout.hpp does not have the public key above");
  }
  const std::size_t size = std::strtoul(argv[2], nullptr, 0);
  const std::size_t sector = std::strtoul(argv[3], nullptr, 0);
  std::ofstream flash(argv[1], std::ios::binary | std::ios::trunc);
  const auto erase_to = [&](std::size_t end) {
    while (static_cast<std::size_t>(flash.tellp()) < end)
      flash.put('\xFF');
  };
  const auto place = [&](std::size_t at, const std::vector<char> &what) {
    erase_to(at);
    flash.write(what.data(), static_cast<std::streamsize>(what.size()));
  };
  place(sector, signed_program(argv[4], example::first_version, maker)); // slot 0, as the factory leaves it
  place(example::download(sector, 0), signed_program(argv[5], example::broken_version, maker));
  place(example::download(sector, 1), signed_program(argv[6], example::last_version, maker));
  erase_to(example::download(sector, 2));
  // The rest stays a hole, and reads as zeros.
  if (example::download(sector, 2) > size)
    fail("the flash is too small");
  flash.seekp(static_cast<std::streamoff>(size - 1));
  flash.put('\0');
  return flash.good() ? 0 : 1;
}
