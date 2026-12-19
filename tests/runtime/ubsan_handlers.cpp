// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The one translation unit defining the __ubsan_handle_* functions for jplcz_structo_ubsan_runtime_tests. Built
// without -fsanitize, like a kernel's handler file.

#include "ubsan_test_hooks.hpp"

#include <structo/runtime/ubsan.hpp>

#include <cstdlib>

namespace ubsan_test {

structo::rt::ubsan_switch reports;
thread_local reloco::array<char, 4096> log_storage{};
thread_local std::size_t log_size = 0;

namespace {
void append(void *, microfmt::string_view sv) noexcept {
  for (char c : sv) {
    if (log_size + 1 < log_storage.size()) {
      log_storage[log_size++] = c;
    }
  }
}
} // namespace

struct traits {
  static bool enabled() noexcept { return reports.enabled(); }
  static void report(const structo::rt::ubsan_report &r) noexcept {
    microfmt::format_to(microfmt::sink{nullptr, append}, "{}\n", r);
  }
  [[noreturn]] static void halt(const structo::rt::ubsan_report &) noexcept { std::abort(); }
};

} // namespace ubsan_test

STRUCTO_UBSAN_RUNTIME(ubsan_test::traits)
STRUCTO_UBSAN_VPTR_RUNTIME(ubsan_test::traits)
