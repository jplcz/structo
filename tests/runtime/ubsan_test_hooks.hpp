// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include <structo/runtime/ubsan.hpp>

#include <cstddef>

namespace ubsan_test {

extern structo::rt::ubsan_switch reports;
// Each report is made on the thread whose check failed, which the test then reads.
extern thread_local reloco::array<char, 4096> log_storage;
extern thread_local std::size_t log_size;

inline reloco::string_view log() noexcept {
  return reloco::string_view(reloco::span<const char>(log_storage).first(log_size));
}
inline void clear_log() noexcept { log_size = 0; }

} // namespace ubsan_test
