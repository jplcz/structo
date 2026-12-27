// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// Threads that borrow a test's locals: reloco::scope joins them all before the locals go away.

#include <gtest/gtest.h>

#include <reloco/scope.hpp>

#include <utility>
#include <vector>

/** The threads of one `with_threads` call. */
class RELOCO_OWNER scoped_threads {
public:
  explicit scoped_threads(reloco::thread_scope &scope RELOCO_LIFETIMEBOUND) noexcept : scope_(scope) {}

  /** Starts a thread running @p f. */
  template <typename F> void spawn(F f) {
    auto h = scope_.spawn(std::move(f));
    ASSERT_TRUE(h.has_value());
    handles_.push_back(std::move(*h));
  }

  /** Waits for every thread started so far. */
  void join() noexcept { handles_.clear(); }

private:
  reloco::thread_scope &scope_;
  std::vector<reloco::scoped_join_handle<void>> handles_; // a dropped handle joins its thread
};

/** Runs `f(threads)`, and joins the threads it started before returning. */
template <typename F> void with_threads(F &&f) {
  const auto r = reloco::scope([&f](reloco::thread_scope &s) noexcept {
    scoped_threads threads(s);
    f(threads);
  });
  ASSERT_TRUE(r.has_value());
}
