// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "runtime.hpp"

#include "platform.hpp"

#include <cstdint>

namespace {

constexpr std::uintptr_t uart_dr = 0x0900'0000;
constexpr std::uintptr_t uart_fr = 0x0900'0018;
constexpr std::uint32_t fr_txff = 1u << 5;

void put(char c) noexcept {
  while ((*reinterpret_cast<volatile std::uint32_t *>(uart_fr) & fr_txff) != 0) {
  }
  *reinterpret_cast<volatile std::uint32_t *>(uart_dr) = static_cast<unsigned char>(c);
}

} // namespace

namespace rt {

void print(const char *text) noexcept {
  for (; *text != '\0'; ++text) {
    if (*text == '\n')
      put('\r');
    put(*text);
  }
}

void print_hex(unsigned long long value) noexcept {
  put('0');
  put('x');
  for (int shift = 60; shift >= 0; shift -= 4)
    put("0123456789abcdef"[(value >> shift) & 0xF]);
}

} // namespace rt

extern "C" {

using init_fn = void (*)();
extern init_fn __init_array_start[];
extern init_fn __init_array_end[];

/** Runs the global constructors (the drivers), as a hosted crt would before main. */
void run_init_array() {
  for (init_fn *fn = __init_array_start; fn != __init_array_end; ++fn)
    (*fn)();
}

[[noreturn]] void baremetal_panic(const char *expression, const char *file, int line, const char *message) noexcept {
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

/** An exception the test does not expect: report it (kind, return address, syndrome) and stop. */
[[noreturn]] void timer_test_fault(unsigned long kind, unsigned long address, unsigned long syndrome) {
  rt::print("\nunexpected exception ");
  rt::print_hex(kind);
  rt::print(" near ");
  rt::print_hex(address);
  rt::print(" syndrome ");
  rt::print_hex(syndrome);
  rt::print("\n");
  platform::exit(101);
}

#if !defined(__aarch64__)
/** 64-bit unsigned division for __aeabi_uldivmod (start_arm.S): shift and subtract. */
unsigned long long udivmod64(unsigned long long n, unsigned long long d, unsigned long long *rem) {
  if (d == 0)
    baremetal_panic("d != 0", __FILE__, __LINE__, "64-bit division by zero");
  unsigned long long q = 0;
  unsigned long long r = 0;
  for (int i = 63; i >= 0; --i) {
    r = (r << 1) | ((n >> i) & 1u);
    if (r >= d) {
      r -= d;
      q |= 1ull << i;
    }
  }
  *rem = r;
  return q;
}
#endif

// The C++ runtime pieces a -nostdlib link still references.
void __cxa_pure_virtual() { baremetal_panic("pure virtual", __FILE__, __LINE__, "pure virtual call"); }
int __cxa_atexit(void (*)(void *), void *, void *) { return 0; } // Nothing is ever torn down.
#if defined(__arm__)
int __aeabi_atexit(void *, void (*)(void *), void *) { return 0; } // The ARM EABI's __cxa_atexit.
#endif
void *__dso_handle = nullptr;

} // extern "C"
