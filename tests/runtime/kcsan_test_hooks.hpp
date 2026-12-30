// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// What the instrumented and the other half of jplcz_structo_kcsan_runtime_tests know of each other. Nothing here is
// inline: the linker could choose the instrumented copy for both.

#include <reloco/array.hpp>
#include <reloco/string_view.hpp>

#include <string>

namespace kcsan_test {

std::string log(); ///< The reports since `clear_log`.
void clear_log();

} // namespace kcsan_test

/** Instrumented code (kcsan_targets.cpp). Each function is what one of two threads does over and over. */
namespace kcsan_targets {

struct pair {
  reloco::string_view name;
  void (*first)() noexcept;
  void (*second)() noexcept;
  reloco::string_view expected; ///< In the report; empty: there must be none.
};
extern const reloco::array<pair, 10> pairs;

/** Atomic operations of every size keep doing what they should: the number of the first that does not, or 0. */
int atomics() noexcept;
/** `memcpy` and friends. */
bool memory() noexcept;

} // namespace kcsan_targets
