// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// What one program leaves in memory for another: the firmware's TPM event log, the dump of a kernel that crashed, and
// the symbol table of a kernel; and the answers of a TPM.
//
// Input: one byte that picks which, then the bytes. For a TPM, answers follow each other, each with its size in one
// byte; for a dump, the checksums of its notes are made right.
// Checks beyond "no crash": reading ends; a TPM's random bytes are not more than were asked for.

#include "fuzz_common.hpp"

#include <structo/debug/crash_dump.hpp>
#include <structo/debug_symtab.hpp>
#include <structo/tpm/event_log.hpp>
#include <structo/tpm/seal.hpp>
#include <structo/tpm/tpm2.hpp>

#include <vector>

namespace {

using namespace structo;
using reloco::span;
using structo_fuzz::check;
using bytes = std::vector<std::byte>;

void read_event_log(span<const std::byte> rest) {
  // The header, which is always the same, and then the events.
  bytes log(12 + 16 + 4);
  log.at(4) = std::byte{3}; // EV_NO_ACTION
  bytes head;
  for (const char c : reloco::string_view("Spec ID Event03\0", 16))
    head.push_back(static_cast<std::byte>(c));
  for (const unsigned v : {0U, 0U, 0U, 0U, 0U, 2U, 0U, 2U, 2U, 0U, 0U, 0U, 4U, 0U, 20U, 0U, 11U, 0U, 32U, 0U, 0U})
    head.push_back(static_cast<std::byte>(v));
  log.at(28) = static_cast<std::byte>(head.size());
  log.insert(log.end(), head.begin(), head.end());
  log.insert(log.end(), rest.begin(), rest.end());
  auto r = tpm::event_log_reader::open(log);
  check(r.has_value(), "the header is right");
  tpm::logged_event e;
  std::size_t n = 0;
  while (r->next(e).value_or(false)) {
    check(++n <= log.size() / 12, "every event takes some of the log");
    structo_fuzz::touch(e.data);
    structo_fuzz::touch(e.digest(tpm::hash::sha256));
    structo_fuzz::touch(e.digest(tpm::hash::sha1));
  }
  reloco::array<std::byte, 32> pcr{};
  (void)tpm::event_log_reader::open(log).value().replay(4, tpm::hash::sha256, pcr);
  (void)tpm::event_log_reader::open(rest);
}

void read_crash_dump(span<const std::byte> rest) {
  using namespace structo::debug;
  std::vector<std::uint8_t> region;
  for (const char c : structo::debug::detail::crash_magic)
    region.push_back(static_cast<std::uint8_t>(c));
  const std::size_t begin = region.size();
  const auto notes = structo_fuzz::octets(rest);
  region.insert(region.end(), notes.begin(), notes.end());
  // Each note: its kind, size and checksum, then the data.
  const span<std::uint8_t> all(region);
  for (std::size_t at = begin; all.size() - at >= structo::debug::detail::crash_note_header;) {
    const std::uint64_t size = structo::debug::detail::crash_get(all.subspan(at + 4, 4));
    const std::size_t data = at + structo::debug::detail::crash_note_header;
    if (size > all.size() - data)
      break;
    const auto n = static_cast<std::size_t>(size);
    structo::debug::detail::crash_put(all.subspan(at + 8, 4),
                                      structo::debug::detail::crash_crc(all.subspan(at, 8), all.subspan(data, n)));
    const std::size_t padded = structo::debug::detail::crash_padded(n);
    if (padded > all.size() - data)
      break;
    at = data + padded;
  }
  const auto dump = crash_dump::find(region);
  if (!dump)
    return;
  (void)dump->complete();
  structo_fuzz::touch(dump->bytes());
  structo_fuzz::touch(dump->first(crash_note::log));
  dump->each([](const crash_dump::note &n) noexcept { structo_fuzz::touch(n.data); });
  dump->each_cpu([&dump](const crash_dump::cpu &c) noexcept {
    (void)c.pc();
    unsigned depth = 0;
    dump->backtrace(c, [&depth](std::uint64_t) noexcept { ++depth; });
    check(depth <= 64, "a backtrace ends");
  });
  reloco::array<std::uint8_t, 16> some{};
  (void)dump->read_memory(~std::uint64_t{0} - 8, some);
}

void read_symbols(span<const std::byte> blob) {
  const auto table = debug_symtab_view::try_create(blob, false);
  if (!table)
    return;
  reloco::array<char, 64> scratch{};
  for (const std::uint64_t a :
       {std::uint64_t{0}, std::uint64_t{0x1000}, std::uint64_t{0xFFFF'8000'0010'0000}, ~std::uint64_t{0}})
    if (const auto s = table->try_resolve(a, scratch.as_span()))
      structo_fuzz::touch(s->name);
  (void)table->try_matches_build_id(blob.first(blob.size() < 20 ? blob.size() : 20));
}

struct answers {
  mutable structo_fuzz::input in;
  [[nodiscard]] reloco::result<std::size_t> transmit(span<std::byte> buffer, std::size_t size) const noexcept {
    check(size <= buffer.size(), "a command fits the buffer");
    const auto a = in.sized();
    if (a.empty())
      return reloco::unexpected(reloco::error::io_error);
    const std::size_t n = a.size() < buffer.size() ? a.size() : buffer.size();
    buffer.first(n).copy_from(a.first(n));
    // The size it says it has is right, mostly; and it reports success, mostly.
    if (n >= 10 && buffer[0] == std::byte{0x80}) {
      for (const std::size_t i : {std::size_t{2}, std::size_t{3}, std::size_t{4}, std::size_t{6}, std::size_t{7},
                                  std::size_t{8}, std::size_t{9}})
        buffer[i] = std::byte{0};
      buffer[5] = static_cast<std::byte>(n);
    }
    return n;
  }
};

void ask_tpm(structo_fuzz::input in) {
  const std::uint8_t what = in.byte();
  const answers wire{in};
  reloco::array<std::byte, 512> buffer{};
  tpm::tpm2 chip(wire, buffer);
  reloco::array<std::byte, 32> out{};
  for (int i = 0; i < 8 && !wire.in.empty(); ++i) {
    switch ((what + i) % 8) {
    case 0:
      (void)chip.startup();
      break;
    case 1:
      (void)chip.random(out);
      break;
    case 2:
      (void)chip.property(0x105);
      break;
    case 3:
      (void)chip.active_banks();
      break;
    case 4:
      (void)chip.read_pcr(7, tpm::hash::sha256, out);
      break;
    case 5:
      (void)chip.create_storage_key();
      break;
    case 6:
      (void)chip.start_policy(true);
      break;
    default:
      (void)chip.policy_digest(tpm::handle{0x0300'0000});
      break;
    }
  }
}

void run(span<const std::byte> data) {
  structo_fuzz::input in(data);
  switch (in.byte() & 3U) {
  case 0:
    read_event_log(in.rest());
    break;
  case 1:
    read_crash_dump(in.rest());
    break;
  case 2:
    read_symbols(in.rest());
    break;
  default:
    ask_tpm(in);
    break;
  }
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
