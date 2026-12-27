// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "runtime.hpp"

#include <reloco/array.hpp>

namespace {

long semihosting(long operation, const void *argument) noexcept {
#if defined(__aarch64__)
  register long x0 asm("x0") = operation;
  register const void *x1 asm("x1") = argument;
  asm volatile("hlt #0xF000" : "+r"(x0) : "r"(x1) : "memory");
  return x0;
#elif defined(__arm__)
  register long r0 asm("r0") = operation;
  register const void *r1 asm("r1") = argument;
  asm volatile("svc #0x123456" : "+r"(r0) : "r"(r1) : "memory", "lr");
  return r0;
#else
  register long a0 asm("a0") = operation;
  register const void *a1 asm("a1") = argument;
  asm volatile(".option push\n.option norvc\n.balign 16\n"
               "slli x0, x0, 0x1f\nebreak\nsrai x0, x0, 7\n.option pop"
               : "+r"(a0)
               : "r"(a1)
               : "memory");
  return a0;
#endif
}

} // namespace

namespace rt {

void print(const char *text) noexcept { semihosting(0x04, text); }

void print_hex(unsigned long long value) noexcept {
  reloco::array<char, 19> text{'0', 'x'};
  for (unsigned i = 0; i < 16; ++i)
    text[2 + i] = "0123456789abcdef"[(value >> (60 - 4 * i)) & 0xF];
  print(text.data());
}

} // namespace rt

namespace platform {

unsigned long now_ms() noexcept { return static_cast<unsigned long>(semihosting(0x10, nullptr)) * 10; }

[[noreturn]] void exit(int code) noexcept {
  const reloco::array<long, 2> why{0x20026, code}; // the application ended
  semihosting(0x20, why.data());
  for (;;) {
  }
}

} // namespace platform

extern "C" {

using init_fn = void (*)();
extern init_fn __init_array_start[];
extern init_fn __init_array_end[];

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

void __cxa_pure_virtual() { baremetal_panic("pure virtual", __FILE__, __LINE__, "pure virtual call"); }
int __cxa_atexit(void (*)(void *), void *, void *) { return 0; }
void *__dso_handle = nullptr;

} // extern "C"
