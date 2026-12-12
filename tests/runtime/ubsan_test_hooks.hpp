// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include <structo/runtime/ubsan.hpp>

#include <cstddef>

namespace ubsan_test {

extern structo::rt::ubsan_switch reports;
extern reloco::array<char, 4096> log_storage;
extern std::size_t log_size;

inline microfmt::string_view log() noexcept { return microfmt::string_view(log_storage.data(), log_size); }
inline void clear_log() noexcept { log_size = 0; }

} // namespace ubsan_test
