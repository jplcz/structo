// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// 64-bit arithmetic that GCC calls its library for on RV32: the riscv64 toolchain has none for this ABI.

#if defined(__riscv) && __riscv_xlen == 32

#include <stdint.h>

union words {
  uint64_t whole;
  struct {
    uint32_t low, high;
  } half;
};

uint64_t __ashldi3(uint64_t v, int n) {
  union words w = {v};
  if (n >= 32) {
    w.half.high = w.half.low << (n - 32);
    w.half.low = 0;
  } else if (n != 0) {
    w.half.high = w.half.high << n | w.half.low >> (32 - n);
    w.half.low <<= n;
  }
  return w.whole;
}

uint64_t __lshrdi3(uint64_t v, int n) {
  union words w = {v};
  if (n >= 32) {
    w.half.low = w.half.high >> (n - 32);
    w.half.high = 0;
  } else if (n != 0) {
    w.half.low = w.half.low >> n | w.half.high << (32 - n);
    w.half.high >>= n;
  }
  return w.whole;
}

int64_t __ashrdi3(int64_t v, int n) {
  uint64_t out = __lshrdi3((uint64_t)v, n);
  if (v < 0 && n != 0)
    out |= __ashldi3(~UINT64_C(0), 64 - n);
  return (int64_t)out;
}

#endif
