// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Enters every idle state that the CPU has, lets the governor choose among them, starts and stops the second CPU, and
// turns the machine off.

#if defined(__aarch64__) || defined(__arm__)
#include "board_arm.hpp"
#elif defined(__riscv)
#include "board_riscv.hpp"
#else
#include "board_x86.hpp"
#endif

#include <atomic>
#include <cstdint>

namespace {

int failures = 0;
void check(bool ok, reloco::string_view what) noexcept {
  rt::print(ok ? "  ok    " : "  FAIL  ");
  for (const char c : what) {
    const char text[2] = {c, '\0'};
    rt::print(text);
  }
  rt::print("\n");
  failures += ok ? 0 : 1;
}

std::atomic<std::uint32_t> second_ran{0};

/** Sleeps with the timer set; for how long, in microseconds, or 0 if that failed. */
std::uint64_t sleep_in(const structo::power::idle_state &s, std::uint32_t us) noexcept {
  const std::uint64_t from = board::now_us();
  board::wake_in(us);
  const bool ok = board::enter(s);
  const std::uint64_t slept = board::now_us() - from;
  board::woke();
  return ok ? slept : 0;
}

} // namespace

extern "C" {

void second_main() {
  second_ran.store(1, std::memory_order_release);
  board::stop_this();
  second_ran.store(2, std::memory_order_release); // It did not stop.
}

#if defined(__i386__) || defined(__x86_64__)
void kernel_main() {
  constexpr unsigned long boot = 0;
#elif defined(__riscv)
void test_main(unsigned long boot) {
#else
void test_main() {
  constexpr unsigned long boot = 0;
#endif
  check(board::begin(boot), "the firmware has what is needed");

  for (const structo::power::idle_state &s : board::states()) {
    bool right = true;
    for (const std::uint32_t us : {2'000u, 20'000u, 5'000u}) {
      const std::uint64_t slept = sleep_in(s, us);
      right = right && slept >= us - us / 50 && slept < us + 200'000; // the host may be busy
    }
    check(right, s.name);
  }

  structo::power::idle_governor<> governor;
  const std::size_t deepest = board::states().size() - 1;
  check(governor.select(board::states(), 50'000'000) == deepest, "a long sleep is a deep one");
  for (int i = 0; i < 20; ++i) { // The governor expects 50 ms, and something wakes the CPU at once.
    (void)governor.select(board::states(), 50'000'000);
    governor.record(3'000);
  }
  check(governor.select(board::states(), 50'000'000) == 0, "unless something wakes the CPU all the time");
  for (int i = 0; i < 20; ++i) {
    const std::size_t s = governor.select(board::states(), 4'000'000);
    governor.record(sleep_in(board::states()[s], 4'000) * 1000);
  }
  check(governor.select(board::states(), 4'000'000) == deepest, "and it sleeps deeply again");

  check(board::start_second(), "the second CPU starts");
  const std::uint64_t from = board::now_us();
  while ((second_ran.load(std::memory_order_acquire) == 0 || !board::second_is_off()) &&
         board::now_us() - from < 5'000'000) {
  }
  check(second_ran.load(std::memory_order_acquire) == 1 && board::second_is_off(), "it runs, and turns itself off");

  rt::print(failures == 0 ? "passed\n" : "failed\n");
  if (failures == 0)
    board::power_off();
  platform::exit(1);
}

} // extern "C"
