// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "test_cell.hpp"

#include <structo/debug/crash_log.hpp>

#include <reloco/array.hpp>
#include <reloco/ring_buffer.hpp>
#include <reloco/spin_lock.hpp>

#include <cstdint>
#include <string>

using namespace structo::debug;
using microfmt::log::level;
using structo::log_ring_sink;

namespace {
std::string log_of(reloco::span<const std::uint8_t> region) {
  std::string s;
  if (const auto d = crash_dump::find(region))
    for (const std::uint8_t c : d->first(crash_note::log))
      s += static_cast<char>(c);
  return s;
}
} // namespace

TEST(CrashLog, TakesTheEndOfTheRing) {
  const test_cell<reloco::array<char, 1024>> storage{};
  const test_cell<reloco::outline_ring_buffer<char>> ring{storage->as_span()};
  const log_ring_sink<reloco::spin_lock> sink(*ring);
  microfmt::log::extended_log_msg m;
  m.lvl = level::warn;
  m.logger_name = "net";
  m.payload = "no carrier";
  m.time = microfmt::instant{} + reloco::duration::from_micros(12'345'678);
  sink.log_impl(m);
  m.logger_name = {};
  m.payload = "a long message, longer than the pieces of 64 bytes in which it is copied out of the ring";
  sink.log_impl(m);

  reloco::array<std::uint8_t, 2048> region{};
  {
    const auto held = sink.lock();
    crash_writer w(region.as_span());
    EXPECT_FALSE(save_log(w, sink, 1024)); // the crash was in there
  }
  EXPECT_EQ(log_of(region.as_span()), "");
  {
    crash_writer w(region.as_span());
    EXPECT_TRUE(save_log(w, sink, 1024));
  }
  std::string warning;
  for (const char c : to_string_view(level::warn))
    warning += c;
  EXPECT_EQ(log_of(region.as_span()),
            "12.345678 " + warning + " net: no carrier\n12.345678 " + warning +
                " a long message, longer than the pieces of 64 bytes in which it is copied out of the ring\n");
}
