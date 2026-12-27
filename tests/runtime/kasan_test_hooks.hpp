// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "../test_global.hpp"

#include <structo/runtime/kasan.hpp>

#include <atomic>
#include <cstddef>
#include <string>

namespace kasan_test {

/** @brief Shadow offset the instrumented sources are compiled with (x86-64 user space: the shadow of [0, 2^47)
 * is [0x7fff8000, 0x10007fff8000), below where Linux places PIE executables, the heap, libraries and stacks). */
inline constexpr std::uintptr_t shadow_offset = 0x7fff8000;

bool shadow_ready() noexcept; ///< Maps the shadow on first use; false if the address range is taken.

extern const test_global<reloco::array<char, 8192>> log_storage;
extern std::atomic<std::size_t> log_size;
extern const test_global<structo::rt::kasan_report> last;
extern std::atomic<std::size_t> report_count;

/** @brief A copy of the log. */
inline std::string log() {
  RELOCO_UNSAFE("only the test's own thread uses the log") {
    return std::string(reloco::string_view(reloco::span<const char>(log_storage.get()).first(log_size)).to_std());
  }
}
inline void clear_log() noexcept {
  log_size = 0;
  report_count = 0;
}

/** @brief A tiny KASAN-aware heap: 32-byte redzones, freed blocks kept poisoned until release_all(). */
void *alloc(std::size_t size) noexcept;
void free(void *p) noexcept;
void release_all() noexcept;

} // namespace kasan_test

// Instrumented code, compiled three times: outline checks, inline checks, and outline with -fno-sanitize-recover.
#define KASAN_TEST_TARGETS(ns)                                                                                         \
  namespace ns {                                                                                                       \
  int global_read(std::size_t i) noexcept;                                                                             \
  int heap_read(const int *p, std::size_t i) noexcept;                                                                 \
  void heap_write(char *p, std::size_t i) noexcept;                                                                    \
  long long heap_read8(const char *p, std::size_t offset) noexcept;                                                    \
  void heap_write16(char *p, std::size_t offset) noexcept;                                                             \
  int stack_read(std::size_t i) noexcept;                                                                              \
  int scope_read(std::size_t i) noexcept;                                                                              \
  int alloca_read(std::size_t n, std::size_t i) noexcept;                                                              \
  int vector_read(std::size_t capacity, std::size_t size, std::size_t i) noexcept;                                     \
  }

KASAN_TEST_TARGETS(kasan_outline)
KASAN_TEST_TARGETS(kasan_inline)
KASAN_TEST_TARGETS(kasan_fatal)

// GCC only (Clang allows these checks only with user-space -fsanitize=address): -fsanitize=pointer-compare,
// pointer-subtract and use-after-return instrumentation, built from kasan_targets_gcc.cpp.
namespace kasan_gcc {
bool less(const int *a, const int *b) noexcept;
long distance(const int *a, const int *b) noexcept;
int frame(std::size_t i) noexcept;
} // namespace kasan_gcc
