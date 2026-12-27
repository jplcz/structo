// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// Static state of fake hardware, reached through stateless policy types (Rust's `static X: SyncUnsafeCell<T>`).

#include <reloco/lifetime.hpp>
#include <reloco/send_sync.hpp>
#include <reloco/unsafe_cell.hpp>

#include <type_traits>
#include <utility>

/** A `const` global whose value changes; `get()` is unsafe, and only the thread running the test calls it. */
template <typename T> class test_global {
public:
  constexpr test_global() = default;
  constexpr explicit test_global(T value) : value_(std::move(value)) {}

  RELOCO_UNSAFE("only the test's own thread uses the value, and holds no other reference to what it changes")
  T &get() const noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("the caller keeps to the terms above") { return value_.get(); }
  }

private:
  reloco::unsafe_cell<T> value_;
};

template <typename T>
struct RELOCO_UNSAFE("get() is unsafe: its callers keep to the test's own thread") reloco::is_sync<test_global<T>>
    : std::true_type {};
