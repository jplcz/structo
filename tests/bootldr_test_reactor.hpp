// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// The boot loader's reactor on simulated time, for tests: the target builds with
// RELOCO_IO_PLATFORM=reloco::io::manual_platform, so time moves only when a test advances it (or the reactor
// waits for a timer with nothing else to do: the clock then jumps to it).

#include <structo/bootldr/reactor.hpp>

#include <reloco/io/manual_platform.hpp>

#include <cstdint>

namespace bootldr_test {

static_assert(std::is_same_v<reloco::io::default_platform, reloco::io::manual_platform>,
              "boot loader tests build with RELOCO_IO_PLATFORM=reloco::io::manual_platform");

/** @brief A reactor on simulated time; `step` advances it and runs a few rounds, like an interrupt-free board. */
struct loop {
  structo::bootldr::reactor r;

  loop() { (void)r.open(); }

  void advance_ms(std::uint64_t ms) {
    reloco::io::manual_platform::advance(r.backend(), reloco::duration::from_millis(ms));
  }
  /** @brief Runs what is ready now, @p n times (a task that yields runs once a round). */
  void rounds(int n) {
    for (int i = 0; i < n; ++i)
      (void)r.poll();
  }
  /** @brief Advances the clock by @p ms, then runs @p n rounds. */
  void step(std::uint64_t ms = 100, int n = 3) {
    advance_ms(ms);
    rounds(n);
  }
  [[nodiscard]] std::uint64_t now_ms() const { return structo::bootldr::now_ms(r); }
};

} // namespace bootldr_test
