// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// GCC only: -fsanitize=kernel-address,pointer-compare,pointer-subtract and --param asan-use-after-return=1, which
// call __sanitizer_ptr_cmp, __sanitizer_ptr_sub and the __asan_stack_malloc_N family.

#include "kasan_test_hooks.hpp"

namespace kasan_gcc {

RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
RELOCO_BEGIN_UNSAFE_CODE

namespace {
template <typename T> void escape(T *p) noexcept { asm volatile("" : : "r"(p) : "memory"); }
} // namespace

__attribute__((noinline)) bool less(const int *a, const int *b) noexcept { return a < b; }

__attribute__((noinline)) long distance(const int *a, const int *b) noexcept { return b - a; }

__attribute__((noinline)) int frame(std::size_t i) noexcept {
  int local[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  escape(local);
  return local[i];
}

RELOCO_END_UNSAFE_CODE
RELOCO_END_UNSAFE_BUFFER_USAGE

} // namespace kasan_gcc
