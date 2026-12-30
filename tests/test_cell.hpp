// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// Parts of a test fixture that refer to each other: a device model, the driver given it, handles to both, and the
// buffers in flight. A driver under test re-enters its environment and completes into the test, so a `ref_cell` would
// refuse the nested borrows; Rust tests keep such parts in `UnsafeCell`s of one leaked bench.

#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>

#include <type_traits>
#include <utility>

/**
 * A fixture member that is used through `const` access: `cell->method()`, `*cell`. Only for fixtures driven by one
 * thread, whose parts are plain objects at fixed addresses for the whole test.
 */
template <typename T> class test_cell {
public:
  template <typename... Args> explicit test_cell(Args &&...args) : value_(make(std::forward<Args>(args)...)) {}
  test_cell(const test_cell &) = delete;
  test_cell &operator=(const test_cell &) = delete;

  T &operator*() const noexcept {
    RELOCO_UNSAFE("only the thread running the test uses the fixture, and its parts stay in place until it ends") {
      return *reloco::unsafe_unbound(&value_);
    }
  }
  T *operator->() const noexcept { return &**this; }

private:
  template <typename... Args> RELOCO_CORO_WRAPPER static T make(Args &&...args) {
    if constexpr (std::is_constructible_v<T, Args &&...>)
      RELOCO_UNSAFE("test code: the arguments are literals, or values that live as long as the test") {
        return T(std::forward<Args>(args)...);
      }
    else
      return T{std::forward<Args>(args)...}; // an aggregate
  }

  RELOCO_UNSAFE("reached only through operator*, on the terms given there") mutable T value_;
};

/**
 * @p value, tied to no borrow (Rust: `Pin::new_unchecked` over a raw pointer): what a test registers with the object
 * under test, which only links it. The caller unregisters or finishes it before it is destroyed.
 */
template <typename T>
RELOCO_UNSAFE("the caller unregisters value from everything that links it before it is destroyed")
T &test_pin(T &value) noexcept {
  RELOCO_UNSAFE("the caller keeps to the terms above") { return *reloco::unsafe_unbound(&value); }
}
