// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// runtime/kcsan.hpp with code that the compiler instrumented (tests/runtime/kcsan_targets.cpp), in two threads. This
// file itself is not instrumented.

#include "runtime/kcsan_test_hooks.hpp"
#include "scoped_threads.hpp"

#include <gtest/gtest.h>

#include <reloco/lifetime.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

namespace {

constexpr std::chrono::seconds patience{20};    // for a race that must be found
constexpr std::chrono::milliseconds quiet{300}; // for one that must not

} // namespace

TEST(Kcsan, FindsRacesAndOnlyThose) {
  for (const kcsan_targets::pair &p : kcsan_targets::pairs) {
    SCOPED_TRACE(p.name.to_std());
    kcsan_test::clear_log();
    std::atomic<bool> stop{false};
    with_threads([&stop, &p](scoped_threads &threads) {
      for (const auto f : {p.first, p.second})
        threads.spawn([&stop, f] {
          while (!stop.load(std::memory_order_relaxed))
            f();
        });
      const auto start = std::chrono::steady_clock::now();
      const auto found = [&p] {
        return !p.expected.empty() && kcsan_test::log().find(p.expected.to_std()) != std::string::npos;
      };
      while (!found() && std::chrono::steady_clock::now() - start <
                             (!p.expected.empty() ? std::chrono::milliseconds(patience) : quiet))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      stop = true;
    });
    if (!p.expected.empty()) {
      EXPECT_NE(kcsan_test::log().find(p.expected.to_std()), std::string::npos) << kcsan_test::log().substr(0, 2000);
      EXPECT_EQ(kcsan_test::log().rfind("BUG: KCSAN: data-race at pc 0x", 0), 0u);
    } else {
      EXPECT_EQ(kcsan_test::log(), "");
    }
  }
}

TEST(Kcsan, AtomicsAndCopiesStillWork) {
  EXPECT_EQ(kcsan_targets::atomics(), 0);
  EXPECT_TRUE(kcsan_targets::memory());
}
