// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "runtime.hpp"

#include "platform.hpp"

namespace rt {

void print(const char *text) noexcept {
  for (; *text != '\0'; ++text) {
    if (*text == '\n')
      platform::uart_put('\r');
    platform::uart_put(static_cast<std::uint8_t>(*text));
  }
}

void print_hex(unsigned long long value) noexcept {
  print("0x");
  for (int shift = 60; shift >= 0; shift -= 4)
    platform::uart_put(static_cast<std::uint8_t>("0123456789abcdef"[(value >> shift) & 0xF]));
}

} // namespace rt

extern "C" {

using init_fn = void (*)();
extern init_fn __init_array_start[];
extern init_fn __init_array_end[];

/** Runs the global constructors, as a hosted crt would before main. */
void run_init_array() {
  for (init_fn *fn = __init_array_start; fn != __init_array_end; ++fn)
    (*fn)();
}

[[gnu::weak]] void before_panic() noexcept {}

[[noreturn]] void baremetal_panic(const char *expression, const char *file, int line, const char *message) noexcept {
  before_panic();
  rt::print("\nPANIC: ");
  rt::print(message != nullptr ? message : "");
  rt::print(" (");
  rt::print(expression != nullptr ? expression : "");
  rt::print(") at ");
  rt::print(file != nullptr ? file : "?");
  rt::print(":");
  rt::print_hex(static_cast<unsigned long long>(line));
  rt::print("\n");
  platform::exit(100);
}

// The C++ runtime pieces a -nostdlib link still references.
void __cxa_pure_virtual() { baremetal_panic("pure virtual", __FILE__, __LINE__, "pure virtual call"); }
int __cxa_atexit(void (*)(void *), void *, void *) { return 0; } // Nothing is ever torn down.
void *__dso_handle = nullptr;

} // extern "C"
