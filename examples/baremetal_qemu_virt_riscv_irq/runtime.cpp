// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "runtime.hpp"

#include "platform.hpp"

namespace {

void put(char c) noexcept {
  while ((platform::uart_reg(platform::uart_lsr) & platform::lsr_thre) == 0) {
  }
  platform::uart_reg(platform::uart_thr) = static_cast<std::uint8_t>(c);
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

void print_hex(unsigned long value) noexcept {
  put('0');
  put('x');
  for (int shift = static_cast<int>(sizeof(value) * 8) - 4; shift >= 0; shift -= 4)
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
  rt::print_hex(static_cast<unsigned long>(line));
  rt::print("\n");
  platform::exit(100);
}

// The C++ runtime pieces a -nostdlib link still references.
void __cxa_pure_virtual() { baremetal_panic("pure virtual", __FILE__, __LINE__, "pure virtual call"); }
int __cxa_atexit(void (*)(void *), void *, void *) { return 0; } // Nothing is ever torn down.
void *__dso_handle = nullptr;

// What GCC calls to find a bit, as the base instruction set has no instruction for it. The one in libgcc does not link,
// as it was compiled for floating-point registers. Not by a loop over the bits: the compiler knows that one, and would
// make a call of the same function of it.
int __ctzsi2(unsigned int v) {
  int n = 0;
  for (int half = 16; half != 0; half /= 2) {
    if ((v & ((1u << half) - 1)) == 0) {
      n += half;
      v >>= half;
    }
  }
  return n;
}
int __clzsi2(unsigned int v) {
  int n = 0;
  for (int half = 16; half != 0; half /= 2) {
    if ((v >> (32 - half)) == 0) {
      n += half;
      v <<= half;
    }
  }
  return n;
}
int __ctzdi2(unsigned long long v) {
  const auto low = static_cast<unsigned int>(v);
  return low != 0 ? __ctzsi2(low) : 32 + __ctzsi2(static_cast<unsigned int>(v >> 32));
}
int __clzdi2(unsigned long long v) {
  const auto high = static_cast<unsigned int>(v >> 32);
  return high != 0 ? __clzsi2(high) : 32 + __clzsi2(static_cast<unsigned int>(v));
}

#if __riscv_xlen == 32
// 64-bit division for RV32 (the drivers convert between durations and timer ticks): the cross toolchain ships no
// RV32 libgcc. Shift-and-subtract; the kernel divides rarely.
unsigned long long __udivmoddi4(unsigned long long n, unsigned long long d, unsigned long long *rem) {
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
  if (rem != nullptr)
    *rem = r;
  return q;
}
unsigned long long __udivdi3(unsigned long long n, unsigned long long d) { return __udivmoddi4(n, d, nullptr); }
unsigned long long __umoddi3(unsigned long long n, unsigned long long d) {
  unsigned long long r = 0;
  (void)__udivmoddi4(n, d, &r);
  return r;
}
// And what it calls to shift 64 bits. In halves, or the compiler would make calls of these functions of them.
unsigned long long __ashldi3(unsigned long long v, int by) {
  const auto low = static_cast<unsigned int>(v);
  const auto high = static_cast<unsigned int>(v >> 32);
  if (by == 0)
    return v;
  const unsigned int to_high = by < 32 ? (high << by) | (low >> (32 - by)) : low << (by - 32);
  const unsigned int to_low = by < 32 ? low << by : 0;
  return (static_cast<unsigned long long>(to_high) << 32) | to_low;
}
unsigned long long __lshrdi3(unsigned long long v, int by) {
  const auto low = static_cast<unsigned int>(v);
  const auto high = static_cast<unsigned int>(v >> 32);
  if (by == 0)
    return v;
  const unsigned int to_low = by < 32 ? (low >> by) | (high << (32 - by)) : high >> (by - 32);
  const unsigned int to_high = by < 32 ? high >> by : 0;
  return (static_cast<unsigned long long>(to_high) << 32) | to_low;
}
#endif

} // extern "C"
