// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The one translation unit defining the __ubsan_handle_* functions for jplcz_structo_ubsan_runtime_tests. Built
// without -fsanitize, like a kernel's handler file.

#include "ubsan_test_hooks.hpp"
#include <reloco/int_ops.hpp>

#include <structo/runtime/ubsan.hpp>

#include <cstdlib>

namespace ubsan_test {

structo::rt::ubsan_switch reports;
const reloco::guarded_mutex<log_buffer> log_state;

namespace {
void append(void *, microfmt::string_view sv) noexcept {
  auto l = log_state.lock();
  for (char c : sv) {
    if (reloco::saturating_sum(l->size, 1U) < l->storage.size()) {
      l->storage[l->size++] = c;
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
