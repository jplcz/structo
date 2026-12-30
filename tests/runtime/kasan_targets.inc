// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Instrumented with -fsanitize=kernel-address; included by kasan_targets_{outline,inline,fatal}.cpp with
// KASAN_TARGET_NS set. Every index is a runtime value, so the compiler cannot prove the accesses out of bounds.

#include "kasan_test_hooks.hpp"

#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>

#include <cstddef>
#include <vector>

namespace KASAN_TARGET_NS {

// Bounds are what is being tested here: raw arrays and pointer arithmetic on purpose.

namespace {
__extension__ typedef __int128 int128;
// A type of its own, so this TU's annotated std::vector instantiation cannot be merged with an unannotated one.
struct element {
  int value;
};
RELOCO_UNSAFE("a C array: the compiler gives it a redzone") int table[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

template <typename T> void escape(T *p) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    asm volatile("" : : "r"(p) : "memory");
  }
}
} // namespace

__attribute__((noinline)) int global_read(std::size_t i) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    return table[i];
  }
}

__attribute__((noinline)) int heap_read(const int *p, std::size_t i) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    return p[i];
  }
}

__attribute__((noinline)) void heap_write(char *p, std::size_t i) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    p[i] = 1;
  }
}

__attribute__((noinline)) long long heap_read8(const char *p, std::size_t offset) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    return *reinterpret_cast<const long long *>(p + offset);
  }
}

__attribute__((noinline)) void heap_write16(char *p, std::size_t offset) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    *reinterpret_cast<int128 *>(p + offset) = 1;
  }
}

__attribute__((noinline)) int stack_read(std::size_t i) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    int local[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    escape(local);
    return local[i];
  }
}

__attribute__((noinline)) int scope_read(std::size_t i) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    int *p = nullptr;
    {
      int inner[4] = {1, 2, 3, 4};
      escape(inner);
      p = reloco::unsafe_unbound(&inner[0]); // used after its scope, on purpose
    }
    return p[i];
  }
}

__attribute__((noinline)) int alloca_read(std::size_t n, std::size_t i) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    if (n > 64) {
      return 0;
    }
    int *p = static_cast<int *>(__builtin_alloca(n * sizeof(int)));
    for (std::size_t k = 0; k < n; ++k) {
      p[k] = static_cast<int>(k);
    }
    escape(p);
    return p[i];
  }
}

// libstdc++ annotates the unused capacity (_GLIBCXX_SANITIZE_VECTOR): reading past size() but inside capacity()
// is a container overflow.
__attribute__((noinline)) int vector_read(std::size_t capacity, std::size_t size, std::size_t i) noexcept {
  RELOCO_UNSAFE("the accesses are what KASAN is tested on: the tests pass the indexes that go out of bounds") {
    std::vector<element> v;
    v.reserve(capacity);
    for (std::size_t k = 0; k < size; ++k) {
      v.push_back(element{static_cast<int>(k)});
    }
    return v.data()[i].value;
  }
}


} // namespace KASAN_TARGET_NS
