// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file crash.cpp
 * @brief A kernel for two CPUs of QEMU's virt board, or of a PC, that crashes, leaves a `structo::debug::crash_dump` in
 * memory and resets. When it runs again it finds the dump, prints it, and sends its bytes to the serial port for
 * scripts/crash_dump.py; crash_test.py then looks at the core file with GDB.
 */

#include "runtime.hpp"

#if defined(__aarch64__) || defined(__arm__)
#include "board_arm.hpp"
#elif defined(__riscv)
#include "board_riscv.hpp"
#else
#include "board_x86.hpp"
#endif

#include <structo/debug/crash_dump.hpp>

#include <reloco/array.hpp>

#include <cstdint>

extern "C" {
bool probe_copy(void *to, const void *from, unsigned long n);
void probe_failed();
void trap(unsigned long kind, board::frame *frame);
void kernel_main();
void second_main();
}

namespace {

/** Memory that neither the kernel nor QEMU's loader touches: 96 MiB into the RAM. */
reloco::span<std::uint8_t> region() noexcept {
#if defined(__aarch64__) || defined(__arm__)
  constexpr std::uintptr_t at = 0x4600'0000;
#elif defined(__riscv)
  constexpr std::uintptr_t at = 0x8600'0000;
#else
  constexpr std::uintptr_t at = 0x0600'0000;
#endif
  return {reinterpret_cast<std::uint8_t *>(at), 64 * 1024};
}

void print(reloco::string_view text) noexcept {
  for (const char c : text)
    board::uart_put(static_cast<std::uint8_t>(c));
}

/** The other CPU's registers, once it has stopped. */
board::frame other_frame;
volatile bool other_stopped = false;

[[noreturn]] void panic(const board::frame &frame, reloco::string_view why) noexcept {
  board::stop_cpus();
  for (int i = 0; i < 100'000'000 && !other_stopped; ++i) {
  }
  const auto read = [](std::uint64_t at, reloco::span<std::uint8_t> out) noexcept {
    return probe_copy(out.data(), reinterpret_cast<const void *>(static_cast<std::uintptr_t>(at)), out.size());
  };
  structo::debug::crash_writer dump(region());
  dump.reason(why);
  dump.cpu<board::arch>(board::current_cpu(), frame);
  if (other_stopped)
    dump.cpu<board::arch>(1 - board::current_cpu(), other_frame);
  dump.stack(board::arch::get(frame, board::arch::sp_register), 1024, read);
  if (other_stopped)
    dump.stack(board::arch::get(other_frame, board::arch::sp_register), 256, read);
  extern volatile int depth;
  dump.memory(reinterpret_cast<std::uintptr_t>(&depth), sizeof(int), read);
  dump.log(1024, [](auto &&put) noexcept { put("the last thing it said\n"); });
  dump.finish();
  board::reset();
}

volatile int depth = 0;

[[gnu::noinline]] int inner(int n) noexcept {
  depth = n;
  const int v = *reinterpret_cast<volatile int *>(board::nowhere); // crashes
  return v + depth;
}
[[gnu::noinline]] int middle(int n) noexcept { return inner(n + 1) + 1; }
[[gnu::noinline]] int outer(int n) noexcept { return middle(n * 2) + depth; }

} // namespace

void trap(unsigned long kind, board::frame *frame) {
  const auto first = reinterpret_cast<std::uintptr_t>(&probe_copy);
  const auto failed = reinterpret_cast<std::uintptr_t>(&probe_failed);
  const std::uint64_t pc = board::arch::get(*frame, board::arch::pc_register);
  switch (board::what(kind)) {
  case board::event::exception:
    if (pc >= first && pc < failed) {
      board::arch::set(*frame, board::arch::pc_register, failed);
      return;
    }
    panic(*frame, "bad memory access");
  case board::event::stop:
    other_frame = *frame;
    other_stopped = true;
    for (;;) {
    }
  case board::event::port:
  case board::event::nothing:
    break;
  }
}

volatile bool second_runs = false;

void kernel_main() {
  if (!board::begin_cpu(0))
    platform::exit(1);
  if (const auto dump = structo::debug::crash_dump::find(region())) {
    structo::debug::print_crash_dump(*dump, print);
    print("dump: ");
    for (const std::uint8_t b : dump->bytes()) {
      const reloco::array<char, 2> digits{"0123456789abcdef"[b >> 4], "0123456789abcdef"[b & 15]};
      print(reloco::string_view(digits.data(), 2));
    }
    print("\n");
    platform::exit(dump->complete() ? 0 : 3);
  }
  print("the first boot\n");
  board::start_second_cpu();
  while (!second_runs) {
  }
  print("crashing\n");
  platform::exit(outer(20));
}

void second_main() {
  if (!board::begin_cpu(1))
    platform::exit(2);
  second_runs = true;
  for (;;) {
  }
}
