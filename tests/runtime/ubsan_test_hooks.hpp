// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include <structo/runtime/ubsan.hpp>

#include <reloco/guarded_mutex.hpp>

#include <cstddef>
#include <string>

namespace ubsan_test {

extern structo::rt::ubsan_switch reports;

struct log_buffer {
  reloco::array<char, 4096> storage{};
  std::size_t size = 0;
};
// Reports may come from any thread whose check failed: the log is one static behind a lock (Rust's
// `static LOG: Mutex<_>`).
extern const reloco::guarded_mutex<log_buffer> log_state;

/** @brief A copy of the log: a view into it would outlive the lock. */
inline std::string log() {
  auto l = log_state.lock();
  return std::string(reloco::string_view(reloco::span<const char>(l->storage).first(l->size)).to_std());
}
inline void clear_log() noexcept { log_state.lock()->size = 0; }

} // namespace ubsan_test
